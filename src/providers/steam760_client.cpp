// SPDX-License-Identifier: MIT
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <Windows.h>
#include <bcrypt.h>
#include <winhttp.h>

#include "steam760_client.h"
#include "coop_yield.h"
#include "miniz.h"

#include <filesystem>

#include <algorithm>
#include <array>
#include <chrono>
#include <limits>
#include <mutex>
#include <stdexcept>
#include <string_view>
#include <thread>

namespace Steam760Native {
namespace {
using Bytes = std::vector<uint8_t>;
constexpr uint32_t AppId = 760;
constexpr size_t MaxResponseBytes = 64 * 1024 * 1024;
constexpr size_t MaxStorageBytes = 64 * 1024 * 1024;

std::mutex& PipeLifecycleMutex() {
    static std::mutex mutex;
    return mutex;
}

template <typename Result, typename... Args>
Result Invoke(void* object, size_t slot, Args... args) {
    using Function = Result(__fastcall*)(void*, Args...);
    return reinterpret_cast<Function>((*reinterpret_cast<void***>(object))[slot])(object, args...);
}

class Message {
public:
    struct Field {
        uint32_t number;
        uint8_t wire;
        uint64_t integer = 0;
        Bytes bytes;
    };

    Message() = default;
    explicit Message(const Bytes& bytes) {
        size_t position = 0;
        while (position < bytes.size()) {
            const auto tag = ReadInteger(bytes, position);
            Field field{static_cast<uint32_t>(tag >> 3), static_cast<uint8_t>(tag & 7)};
            if (!field.number || tag >> 3 > 0x1fffffff) Invalid();
            switch (field.wire) {
            case 0: field.integer = ReadInteger(bytes, position); break;
            case 1: case 5: {
                const size_t length = field.wire == 1 ? 8 : 4;
                if (length > bytes.size() - position) Invalid();
                for (size_t i = 0; i < length; ++i)
                    field.integer |= uint64_t(bytes[position++]) << (8 * i);
                break;
            }
            case 2: {
                const auto length = ReadInteger(bytes, position);
                if (length > bytes.size() - position) Invalid();
                field.bytes.assign(bytes.begin() + position, bytes.begin() + position + static_cast<size_t>(length));
                position += static_cast<size_t>(length);
                break;
            }
            default: Invalid();
            }
            fields.push_back(std::move(field));
        }
    }

    void Number(uint32_t field, uint64_t number) {
        AppendInteger(encoded, uint64_t(field) << 3);
        AppendInteger(encoded, number);
    }
    void Data(uint32_t field, const Bytes& bytes) {
        AppendInteger(encoded, (uint64_t(field) << 3) | 2);
        AppendInteger(encoded, bytes.size());
        encoded.insert(encoded.end(), bytes.begin(), bytes.end());
    }
    void Text(uint32_t field, const std::string& text) {
        Data(field, Bytes(text.begin(), text.end()));
    }
    uint64_t Number(uint32_t field, uint64_t defaultValue = 0) const {
        const auto* value = Find(field);
        if (!value) return defaultValue;
        if (value->wire != 0 && value->wire != 1 && value->wire != 5) Invalid();
        return value->integer;
    }
    Bytes Data(uint32_t field) const {
        const auto* value = Find(field);
        if (!value) return {};
        if (value->wire != 2) Invalid();
        return value->bytes;
    }
    std::string Text(uint32_t field) const {
        const auto value = Data(field);
        return std::string(value.begin(), value.end());
    }
    bool Has(uint32_t field) const { return Find(field) != nullptr; }
    const Bytes& Encode() const { return encoded; }
    std::vector<Field> fields;

private:
    const Field* Find(uint32_t number) const {
        const auto it = std::find_if(fields.begin(), fields.end(),
            [number](const Field& field) { return field.number == number; });
        return it == fields.end() ? nullptr : &*it;
    }
    [[noreturn]] static void Invalid() { throw Error("invalid_cloud_response"); }
    static uint64_t ReadInteger(const Bytes& bytes, size_t& position) {
        uint64_t value = 0;
        for (unsigned shift = 0; shift < 64; shift += 7) {
            if (position == bytes.size()) Invalid();
            const auto byte = bytes[position++];
            if (shift == 63 && byte > 1) Invalid();
            value |= uint64_t(byte & 0x7f) << shift;
            if (!(byte & 0x80)) return value;
        }
        Invalid();
    }
    static void AppendInteger(Bytes& bytes, uint64_t number) {
        do {
            auto byte = static_cast<uint8_t>(number & 0x7f);
            number >>= 7;
            bytes.push_back(byte | (number ? 0x80 : 0));
        } while (number);
    }
    Bytes encoded;
};

std::wstring Wide(const std::string& text) {
    const auto length = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, text.data(),
        static_cast<int>(text.size()), nullptr, 0);
    if (!length && !text.empty()) throw Error("invalid_cloud_url");
    std::wstring wide(length, L'\0');
    MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, text.data(),
        static_cast<int>(text.size()), wide.data(), length);
    return wide;
}

class InternetHandle final {
public:
    explicit InternetHandle(HINTERNET value) : value(value) {
        if (!value) throw Error("cloud_http_open_failed");
    }
    ~InternetHandle() { WinHttpCloseHandle(value); }
    InternetHandle(const InternetHandle&) = delete;
    InternetHandle& operator=(const InternetHandle&) = delete;
    HINTERNET value;
};

Bytes Transfer(const wchar_t* method, const Message& info, uint32_t hostField,
               uint32_t pathField, uint32_t secureField, uint32_t headersField,
               const Bytes& body = {}) {
    const auto host = info.Text(hostField);
    const auto path = info.Text(pathField);
    if (host.empty() || host.find_first_of("/\\\r\n@?#") != host.npos ||
        path.empty() || path.front() != '/' || path.find_first_of("\r\n") != path.npos ||
        host.find('\0') != host.npos || path.find('\0') != path.npos)
        throw Error("invalid_cloud_url");
    const auto url = Wide(std::string(info.Number(secureField) ? "https://" : "http://") + host + path);
    URL_COMPONENTS parts{};
    parts.dwStructSize = sizeof(parts);
    parts.dwHostNameLength = parts.dwUrlPathLength = parts.dwExtraInfoLength = DWORD(-1);
    if (!WinHttpCrackUrl(url.c_str(), static_cast<DWORD>(url.size()), 0, &parts))
        throw Error("invalid_cloud_url");
    const std::wstring hostname(parts.lpszHostName, parts.dwHostNameLength);
    const std::wstring target = std::wstring(parts.lpszUrlPath, parts.dwUrlPathLength) +
        std::wstring(parts.lpszExtraInfo, parts.dwExtraInfoLength);
    InternetHandle session(WinHttpOpen(L"CloudRedirect/SteamCloud760", WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY,
        WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0));
    WinHttpSetTimeouts(session.value, 10000, 15000, 30000, 30000);
    InternetHandle connection(WinHttpConnect(session.value, hostname.c_str(), parts.nPort, 0));
    InternetHandle request(WinHttpOpenRequest(connection.value, method, target.c_str(), nullptr,
        WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES,
        parts.nScheme == INTERNET_SCHEME_HTTPS ? WINHTTP_FLAG_SECURE : 0));
    const DWORD redirects = WINHTTP_OPTION_REDIRECT_POLICY_NEVER;
    WinHttpSetOption(request.value, WINHTTP_OPTION_REDIRECT_POLICY,
        const_cast<DWORD*>(&redirects), sizeof(redirects));
    std::wstring headers;
    for (const auto& field : info.fields) {
        if (field.number != headersField) continue;
        if (field.wire != 2) throw Error("invalid_cloud_headers");
        const Message header(field.bytes);
        const auto name = header.Text(1), value = header.Text(2);
        if (name.empty() || name.find_first_of(":\r\n") != name.npos ||
            value.find_first_of("\r\n") != value.npos ||
            name.find('\0') != name.npos || value.find('\0') != value.npos)
            throw Error("invalid_cloud_headers");
        headers += Wide(name + ": " + value + "\r\n");
    }
    if (!WinHttpSendRequest(request.value, headers.c_str(), static_cast<DWORD>(headers.size()),
            body.empty() ? WINHTTP_NO_REQUEST_DATA : const_cast<uint8_t*>(body.data()),
            static_cast<DWORD>(body.size()), static_cast<DWORD>(body.size()), 0) ||
        !WinHttpReceiveResponse(request.value, nullptr))
        throw Error("cloud_http_transfer_failed");
    DWORD status = 0, size = sizeof(status);
    if (!WinHttpQueryHeaders(request.value, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
            WINHTTP_HEADER_NAME_BY_INDEX, &status, &size, WINHTTP_NO_HEADER_INDEX) ||
        status < 200 || status >= 300)
        throw Error("cloud_http_status_failed");
    Bytes result;
    std::array<uint8_t, 65536> buffer{};
    for (;;) {
        DWORD count = 0;
        if (!WinHttpReadData(request.value, buffer.data(), static_cast<DWORD>(buffer.size()), &count))
            throw Error("cloud_http_read_failed");
        if (!count) break;
        if (result.size() + count > MaxStorageBytes)
            throw Error("cloud_file_too_large");
        result.insert(result.end(), buffer.begin(), buffer.begin() + count);
    }
    return result;
}

Bytes Sha1(const Bytes& bytes) {
    BCRYPT_ALG_HANDLE algorithm = nullptr;
    if (BCryptOpenAlgorithmProvider(&algorithm, BCRYPT_SHA1_ALGORITHM, nullptr, 0) < 0)
        throw Error("cloud_hash_failed");
    Bytes result(20);
    const auto status = BCryptHash(algorithm, nullptr, 0,
        bytes.empty() ? nullptr : const_cast<uint8_t*>(bytes.data()),
        static_cast<ULONG>(bytes.size()), result.data(), static_cast<ULONG>(result.size()));
    BCryptCloseAlgorithmProvider(algorithm, 0);
    if (status < 0) throw Error("cloud_hash_failed");
    return result;
}

Bytes DecompressCloudFile(const Bytes& downloaded, size_t rawSize) {
    mz_zip_archive archive{};
    if (!mz_zip_reader_init_mem(&archive, downloaded.data(), downloaded.size(), 0))
        throw Error("invalid_cloud_compression");
    struct CloseArchive {
        mz_zip_archive& archive;
        ~CloseArchive() { mz_zip_reader_end(&archive); }
    } close{archive};
    mz_zip_archive_file_stat entry{};
    // Steam's compression wrapper contains one file named "z". The protocol's
    // distinct raw/wire sizes, rather than a ZIP signature, select this path.
    if (mz_zip_reader_get_num_files(&archive) != 1 ||
        !mz_zip_reader_file_stat(&archive, 0, &entry) ||
        mz_zip_reader_get_filename(&archive, 0, nullptr, 0) != 2 ||
        std::string_view(entry.m_filename) != "z" ||
        entry.m_is_directory || entry.m_is_encrypted || !entry.m_is_supported ||
        entry.m_uncomp_size != rawSize)
        throw Error("invalid_cloud_compression");
    Bytes result(rawSize);
    uint8_t empty = 0;
    if (!mz_zip_reader_extract_to_mem(&archive, 0,
            result.empty() ? &empty : result.data(), result.size(), 0))
        throw Error("invalid_cloud_compression");
    return result;
}

std::string Hex(const Bytes& bytes) {
    constexpr char digits[] = "0123456789abcdef";
    std::string result;
    result.reserve(bytes.size() * 2);
    for (const auto byte : bytes) {
        result.push_back(digits[byte >> 4]);
        result.push_back(digits[byte & 15]);
    }
    return result;
}

Message AppRequest() {
    Message request;
    request.Number(1, AppId);
    return request;
}
} // namespace

struct Client::Impl {
    HMODULE module = nullptr;
    void* client = nullptr;
    void* messages = nullptr;
    int32_t pipe = 0;
    int32_t user = 0;
    uint32_t account = 0;

    ~Impl() {
        {
            std::lock_guard lock(PipeLifecycleMutex());
            if (client && user) Invoke<void>(client, 4, pipe, user);
            if (client && pipe) Invoke<bool>(client, 1, pipe);
        }
        if (module) FreeLibrary(module);
    }
};

Client::Client(const std::string& steamPath) : impl_(std::make_unique<Impl>()) {
    const auto directory = std::filesystem::path(std::u8string(steamPath.begin(), steamPath.end()));
    if (!directory.is_absolute() || !std::filesystem::is_directory(directory) ||
        !std::filesystem::is_regular_file(directory / L"steamclient64.dll"))
        throw Error("invalid_steam_directory");
    impl_->module = LoadLibraryExW((directory / L"steamclient64.dll").c_str(), nullptr,
        LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_DEFAULT_DIRS);
    if (!impl_->module) throw Error("steamclient_load_failed");
    using CreateInterface = void*(__cdecl*)(const char*, int*);
    const auto create = reinterpret_cast<CreateInterface>(GetProcAddress(impl_->module, "CreateInterface"));
    if (!create) throw Error("steamclient_factory_unavailable");
    impl_->client = create("SteamClient020", nullptr);
    if (!impl_->client) throw Error("steam_client_interface_unavailable");
    {
        // Steam documents pipe creation, user connection and both release
        // methods as non-thread-safe. No network wait holds this mutex.
        std::lock_guard lock(PipeLifecycleMutex());
        impl_->pipe = Invoke<int32_t>(impl_->client, 0);
        if (impl_->pipe) impl_->user = Invoke<int32_t>(impl_->client, 2, impl_->pipe);
    }
    if (!impl_->pipe) throw Error("steam_pipe_unavailable");
    if (!impl_->user) throw Error("steam_user_unavailable");
    void* user = Invoke<void*>(impl_->client, 5, impl_->user, impl_->pipe, "SteamUser023");
    if (!user || !Invoke<bool>(user, 1)) throw Error("steam_user_not_logged_in");
    uint64_t steamId = 0;
    const auto returned = Invoke<uint64_t>(user, 2, &steamId);
    if ((steamId >> 32) != 0x01100001) steamId = returned;
    if ((steamId >> 32) != 0x01100001 || !(impl_->account = static_cast<uint32_t>(steamId)))
        throw Error("steam_account_id_unavailable");
    void* remote = Invoke<void*>(impl_->client, 17, impl_->user, impl_->pipe,
        "STEAMREMOTESTORAGE_INTERFACE_VERSION016");
    if (!remote) throw Error("steam_remote_storage_unavailable");
    if (!Invoke<bool>(remote, 21)) throw Error("cloud_disabled");
    impl_->messages = Invoke<void*>(impl_->client, 12, impl_->user, impl_->pipe,
        "STEAMUNIFIEDMESSAGES_INTERFACE_VERSION001");
    if (!impl_->messages) throw Error("steam_unified_messages_unavailable");
}

Client::~Client() = default;

uint32_t Client::AccountId() const { return impl_->account; }

bool Client::Notify(const char* method, const Bytes& request) {
    return Invoke<bool>(impl_->messages, 4, method, request.data(),
        static_cast<uint32_t>(request.size()));
}

Bytes Client::Call(const char* method, const Bytes& request) {
    // ISteamUnifiedMessages001, as exposed by the installed Steam client.
    const auto handle = Invoke<uint64_t>(impl_->messages, 0, method, request.data(),
        static_cast<uint32_t>(request.size()), uint64_t(0));
    if (!handle) throw Error("cloud_request_failed");
    struct Release {
        void* messages;
        uint64_t handle;
        ~Release() { Invoke<bool>(messages, 3, handle); }
    } release{impl_->messages, handle};
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(30);
    uint32_t length = 0;
    int32_t result = 0;
    while (!Invoke<bool>(impl_->messages, 1, handle, &length, &result)) {
        if (std::chrono::steady_clock::now() >= deadline)
            throw Error("cloud_request_timeout");
        CoopYield::YieldNow();
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    if (result != 1) throw Error("cloud_request_eresult_" + std::to_string(result), result);
    if (length > MaxResponseBytes) throw Error("cloud_response_too_large");
    // Empty protobuf responses are complete at ResponseInfo. Steam rejects a
    // zero-length GetMethodResponseData buffer even when its address is valid.
    if (!length) return {};
    Bytes response(length);
    if (!Invoke<bool>(impl_->messages, 2, handle, response.data(), length, false))
        throw Error("cloud_response_read_failed");
    return response;
}

bool Client::List(std::vector<File>& files) {
    auto request = AppRequest();
    request.Number(2, 0); // Full server inventory, including on a fresh computer.
    const Message response(Call("Cloud.GetAppFileChangelist#1", request.Encode()));
    if (response.Number(3)) throw Error("incomplete_cloud_inventory");
    std::vector<std::string> prefixes;
    for (const auto& field : response.fields) {
        if (field.number == 4 && field.wire == 2)
            prefixes.emplace_back(field.bytes.begin(), field.bytes.end());
    }
    std::vector<File> inventory;
    for (const auto& field : response.fields) {
        if (field.number != 2) continue;
        if (field.wire != 2) throw Error("invalid_cloud_inventory");
        const Message entry(field.bytes);
        if (entry.Number(5) != 0) continue; // Forgotten and explicitly deleted files.
        auto name = entry.Text(1);
        const auto index = entry.Number(7);
        if (!prefixes.empty()) {
            if (index >= prefixes.size()) throw Error("invalid_cloud_path_prefix");
            name = prefixes[static_cast<size_t>(index)] + name;
        } else if (index) throw Error("invalid_cloud_path_prefix");
        if (name.empty() || name.find('\0') != name.npos ||
            entry.Number(3) > uint64_t(std::numeric_limits<int64_t>::max()))
            throw Error("invalid_cloud_inventory");
        const auto sha = entry.Data(2);
        if (sha.size() != 20) throw Error("invalid_cloud_inventory_hash");
        inventory.push_back({std::move(name), entry.Number(4), entry.Number(3), sha});
    }
    files = std::move(inventory);
    return true;
}

QuotaUsage Client::QueryQuota() {
    auto request = AppRequest();
    const Message response(Call("Cloud.ClientGetAppQuotaUsage#1", request.Encode()));
    QuotaUsage quota;
    quota.usedFiles = response.Number(1);
    quota.usedBytes = response.Number(2);
    quota.maxFiles = response.Number(3);
    quota.maxBytes = response.Number(4);
    if (!quota.maxBytes) throw Error("cloud_quota_unavailable");
    return quota;
}

bool Client::Read(const std::string& name, Bytes& bytes, File* metadata) {
    auto request = AppRequest();
    request.Text(2, name);
    const Message response(Call("Cloud.ClientFileDownload#1", request.Encode()));
    if (response.Number(1) != AppId || response.Number(6))
        throw Error("invalid_cloud_download");
    if (response.Number(11)) throw Error("unsupported_cloud_encryption");
    const auto size = response.Number(3);
    const auto wireSize = response.Number(2);
    if (size > MaxStorageBytes || wireSize > MaxStorageBytes)
        throw Error("cloud_file_too_large");
    auto downloaded = Transfer(L"GET", response, 7, 8, 9, 10);
    if (downloaded.size() != wireSize)
        throw Error("cloud_download_verification_failed");
    if (size != wireSize)
        downloaded = DecompressCloudFile(downloaded, static_cast<size_t>(size));
    if (downloaded.size() != size || response.Data(4) != Sha1(downloaded))
        throw Error("cloud_download_verification_failed");
    bytes = std::move(downloaded);
    if (metadata) *metadata = {name, size, response.Number(5), response.Data(4)};
    return true;
}

bool Client::Write(const std::string& name, const uint8_t* data, size_t length, uint64_t batchId) {
    if (length > MaxStorageBytes) throw Error("cloud_file_too_large");
    Bytes bytes;
    if (length) bytes.assign(data, data + length);
    const auto digest = Hex(Sha1(bytes));
    auto request = AppRequest();
    request.Number(2, bytes.size());
    request.Text(3, name);
    request.Text(4, digest);
    request.Text(6, "all");
    if (batchId) request.Number(9, batchId);
    const Message upload(Call("Cloud.BeginHTTPUpload#1", request.Encode()));
    try {
        Transfer(L"PUT", upload, 3, 4, 5, 6, bytes);
    } catch (const Error&) {
        Message abort;
        abort.Number(1, 0);
        abort.Number(2, AppId);
        abort.Text(3, digest);
        abort.Text(4, name);
        Call("Cloud.CommitHTTPUpload#1", abort.Encode());
        throw;
    }
    Message commit;
    commit.Number(1, 1);
    commit.Number(2, AppId);
    commit.Text(3, digest);
    commit.Text(4, name);
    const Message response(Call("Cloud.CommitHTTPUpload#1", commit.Encode()));
    if (response.Number(1) != 1) throw Error("cloud_upload_not_committed");
    if (!batchId) {
        Bytes verified;
        Read(name, verified);
        if (verified != bytes) throw Error("cloud_upload_verification_failed");
    }
    return true;
}

bool Client::WriteGame(const std::string& name, const Bytes& bytes,
                       uint64_t timestamp, uint32_t platforms, uint64_t batchId) {
    const auto sha = Sha1(bytes);
    auto request = AppRequest();
    request.Number(2, bytes.size());
    request.Number(3, bytes.size());
    request.Data(4, sha);
    request.Number(5, timestamp);
    request.Text(6, name);
    request.Number(7, platforms);
    request.Number(10, 0); // The local save is not encrypted.
    if (batchId) request.Number(13, batchId);
    const Message upload(Call("Cloud.ClientBeginFileUpload#1", request.Encode()));
    const auto commit = [&](bool succeeded) {
        Message message;
        message.Number(1, succeeded);
        message.Number(2, AppId);
        message.Data(3, sha);
        message.Text(4, name);
        return Message(Call("Cloud.ClientCommitFileUpload#1", message.Encode()));
    };
    try {
        if (upload.Number(1)) throw Error("unsupported_cloud_encryption");
        for (const auto& field : upload.fields) {
            if (field.number != 2) continue;
            if (field.wire != 2) throw Error("invalid_cloud_upload_block");
            const Message block(field.bytes);
            const wchar_t* method = nullptr;
            switch (block.Number(4)) {
            case 1: method = L"GET"; break;
            case 2: method = L"HEAD"; break;
            case 3: method = L"POST"; break;
            case 4: method = L"PUT"; break;
            case 5: method = L"DELETE"; break;
            case 6: method = L"OPTIONS"; break;
            case 7: method = L"PATCH"; break;
            default: throw Error("invalid_cloud_upload_method");
            }
            Bytes payload;
            if (block.Has(8)) {
                payload = block.Data(8);
            } else {
                const auto offset = block.Number(6), length = block.Number(7);
                if (offset > bytes.size() || length > bytes.size() - offset)
                    throw Error("invalid_cloud_upload_block");
                payload.assign(bytes.begin() + static_cast<size_t>(offset),
                               bytes.begin() + static_cast<size_t>(offset + length));
            }
            Transfer(method, block, 1, 2, 3, 5, payload);
        }
    } catch (const Error&) {
        commit(false);
        throw;
    }
    for (int attempt = 0; attempt < 3; ++attempt) {
        try {
            if (commit(true).Number(1) == 1) return true;
            if (attempt == 2) break;
        } catch (const Error& error) {
            // A duplicate commit means an earlier attempt already landed. Other
            // generic failures are worth a bounded retry before reporting back.
            if (error.result == 29) return true;
            if (attempt == 2 || error.result != 2) throw;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(250 * (attempt + 1)));
    }
    throw Error("cloud_upload_not_committed");
}

bool Client::Delete(const std::string& name, uint64_t batchId) {
    Message request;
    request.Text(1, name);
    request.Number(2, AppId);
    if (batchId) request.Number(3, batchId);
    try {
        Call("Cloud.Delete#1", request.Encode());
    } catch (const Error& error) {
        // Deletes are idempotent; DuplicateRequest means the file is already gone.
        if (error.result != 29) throw;
    }
    if (batchId) return true;
    std::vector<File> files;
    List(files);
    return std::none_of(files.begin(), files.end(), [&](const File& file) { return file.name == name; });
}

} // namespace Steam760Native
