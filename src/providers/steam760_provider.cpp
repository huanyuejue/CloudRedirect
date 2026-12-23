#include "steam760_provider.h"
#include "json.h"
#include "log.h"
#include "steam760_rpc.h"
#include "steam760_runtime.h"

#include <chrono>
#include <charconv>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <limits>
#include <string_view>
#include <thread>
#include <unordered_set>

namespace fs = std::filesystem;
namespace {
constexpr size_t MaxFileBytes = 64 * 1024 * 1024;

// 760 在游戏退出批上传期间会以 EResult 10 (Busy) / 108 (TooManyPending)
// 拒绝同一账号的 metadata 读写。批次未清空时稍等再试，避免把整批存档上传
// 的好几秒到几分钟都误记成 metadata 的硬失败并弹出存档同步错误。
template <typename Operation>
auto RetryWhileGameBatch(const char* action, Operation&& operation) -> decltype(operation()) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::minutes(10);
    bool announced = false;
    for (;;) {
        try {
            return operation();
        } catch (const Steam760Native::Error& error) {
            if ((error.result == 10 || error.result == 108) &&
                Steam760Runtime::HasActiveGameBatch() &&
                std::chrono::steady_clock::now() < deadline) {
                if (!announced) {
                    LOG("[Steam760Provider] %s waiting for the active game upload batch: %s",
                        action, error.what());
                    announced = true;
                }
                std::this_thread::sleep_for(std::chrono::milliseconds(250));
                continue;
            }
            throw;
        }
    }
}

fs::path Path(const std::string& value) {
    return fs::path(std::u8string(value.begin(), value.end()));
}

bool Id(std::string_view text, uint32_t& value, bool zero = false) {
    if (text.empty() || (text.size() > 1 && text.front() == '0')) return false;
    const auto converted = std::from_chars(text.data(), text.data() + text.size(), value);
    return converted.ec == std::errc{} && converted.ptr == text.data() + text.size() &&
        (zero || value != 0);
}

// This is the external provider path boundary. Repository metadata includes
// the account-wide app 0, and the game-file view requires a real game AppID.
bool LogicalPath(std::string_view path, bool prefix, bool metadata, uint32_t& account) {
    if (prefix && path.empty()) {
        account = 0;
        return true;
    }
    if (path.empty() || path.find_first_of("\\:") != path.npos) return false;
    for (const unsigned char value : path)
        if (value < 0x20 || value == 0x7f) return false;
    if (prefix && path.ends_with('/')) path.remove_suffix(1);
    const auto accountEnd = path.find('/');
    if (!Id(path.substr(0, accountEnd), account)) return false;
    if (accountEnd == path.npos) return prefix;
    const auto appEnd = path.find('/', accountEnd + 1);
    uint32_t app = 0;
    if (!Id(path.substr(accountEnd + 1, appEnd == path.npos ? path.size() - accountEnd - 1 :
            appEnd - accountEnd - 1), app, metadata) || (!metadata && app == 760))
        return false;
    if (appEnd == path.npos) return prefix;
    size_t begin = appEnd + 1;
    if (begin == path.size()) return false;
    while (begin < path.size()) {
        const auto end = path.find('/', begin);
        const auto segment = path.substr(begin, end == path.npos ? path.size() - begin : end - begin);
        if (segment.empty() || segment == "." || segment == "..") return false;
        if (end == path.npos) return true;
        begin = end + 1;
        if (begin == path.size()) return false;
    }
    return false;
}

bool InPrefix(const std::string& path, const std::string& prefix) {
    if (prefix.empty()) return true;
    if (prefix.ends_with('/')) return path.starts_with(prefix);
    return path == prefix || path.starts_with(prefix + "/");
}

void Failure(const char* operation, const std::runtime_error& error) {
    LOG("[Steam760Provider] %s failed: %s", operation, error.what());
}
} // namespace

bool Steam760Provider::Init(const std::string& configPath) {
    try {
        std::ifstream input(Path(configPath), std::ios::binary);
        if (!input) return false;
        const auto config = Json::Parse(std::string(std::istreambuf_iterator<char>(input), {}));
        const auto steamPath = config["steam_path"].str();
        const auto steam = Path(steamPath);
        if (!steam.is_absolute() || !fs::is_regular_file(steam / L"steamclient64.dll")) return false;
        steamPath_ = steamPath;
        initialized_.store(true);
        return true;
    } catch (const std::runtime_error& error) {
        Failure("initialize", error);
        return false;
    }
}

void Steam760Provider::Shutdown() {
    initialized_.store(false);
    account_.store(0);
}

std::string Steam760Provider::NativePath(const std::string& path) const {
    return view_ == CloudProviderView::Files
        ? std::string(Steam760::kFileRoot) + path.substr(path.find('/') + 1)
        : "cr/" + path;
}

bool Steam760Provider::Upload(const std::string& path, const uint8_t* data, size_t length) {
    uint32_t expected = 0;
    if (!initialized_.load() || length > MaxFileBytes ||
        !LogicalPath(path, false, view_ == CloudProviderView::Repository, expected)) return false;
    try {
        Steam760Native::Client client(steamPath_);
        if (client.AccountId() != expected) return false;
        return RetryWhileGameBatch("upload", [&] {
            return client.Write(NativePath(path), data, length);
        });
    } catch (const std::runtime_error& error) {
        Failure("upload", error);
        return false;
    }
}

ICloudProvider::DownloadStatus Steam760Provider::DownloadWithStatus(
    const std::string& path, std::vector<uint8_t>& outData) {
    outData.clear();
    uint32_t expected = 0;
    if (!initialized_.load() ||
        !LogicalPath(path, false, view_ == CloudProviderView::Repository, expected))
        return DownloadStatus::Error;
    try {
        Steam760Native::Client client(steamPath_);
        if (client.AccountId() != expected) return DownloadStatus::Error;
        return RetryWhileGameBatch("download", [&] {
            return client.Read(NativePath(path), outData) ? DownloadStatus::Ok
                                                          : DownloadStatus::Error;
        });
    } catch (const Steam760Native::Error& error) {
        // 760 reports an absent path as FileNotFound. That is an expected answer
        // for existence probes, not a failure worth logging as an error.
        if (error.result == 9) return DownloadStatus::Missing;
        Failure("download", error);
        return DownloadStatus::Error;
    } catch (const std::runtime_error& error) {
        Failure("download", error);
        return DownloadStatus::Error;
    }
}

bool Steam760Provider::Download(const std::string& path, std::vector<uint8_t>& outData) {
    return DownloadWithStatus(path, outData) == DownloadStatus::Ok;
}

bool Steam760Provider::Remove(const std::string& path) {
    uint32_t expected = 0;
    const bool metadata = view_ == CloudProviderView::Repository;
    if (!initialized_.load()) return false;
    if (!LogicalPath(path, false, metadata, expected)) {
        // Account and game directories are virtual. Accept an empty one only
        // after a complete account-bound server listing confirms it is empty.
        if (path.empty() || path.ends_with('/') || !LogicalPath(path, true, metadata, expected))
            return false;
        std::vector<FileInfo> files;
        return ListChecked(path, files) && files.empty();
    }
    try {
        Steam760Native::Client client(steamPath_);
        if (client.AccountId() != expected) return false;
        return client.Delete(NativePath(path));
    } catch (const std::runtime_error& error) {
        Failure("delete", error);
        return false;
    }
}

ICloudProvider::ExistsStatus Steam760Provider::CheckExists(const std::string& path) {
    uint32_t expected = 0;
    if (!LogicalPath(path, false, view_ == CloudProviderView::Repository, expected))
        return ExistsStatus::Error;
    std::vector<FileInfo> files;
    if (!ListChecked(path, files)) return ExistsStatus::Error;
    return std::any_of(files.begin(), files.end(), [&](const FileInfo& file) {
        return file.path == path;
    }) ? ExistsStatus::Exists : ExistsStatus::Missing;
}

std::vector<ICloudProvider::FileInfo> Steam760Provider::List(const std::string& prefix) {
    account_.store(0);
    uint32_t expected = 0;
    const bool metadata = view_ == CloudProviderView::Repository;
    if (!initialized_.load()) throw Steam760Native::Error("steam760_provider_not_initialized");
    if (!LogicalPath(prefix, true, metadata, expected))
        throw Steam760Native::Error("invalid_cloud_logical_prefix");
    Steam760Native::Client client(steamPath_);
    const auto account = client.AccountId();
    if (expected && account != expected) throw Steam760Native::Error("steam_account_mismatch");
    const auto accountText = std::to_string(account);
    const auto metadataPrefix = "cr/" + accountText + "/";
    std::vector<Steam760Native::File> inventory;
    client.List(inventory);
    std::vector<FileInfo> files;
    std::unordered_set<std::string> seen;
    for (const auto& file : inventory) {
        std::string logical;
        if (metadata) {
            if (!file.name.starts_with(metadataPrefix)) continue;
            logical = file.name.substr(3);
        } else {
            if (file.name.find('\\') != std::string::npos)
                throw Steam760Native::Error("invalid_cloud_inventory");
            if (!file.name.starts_with(Steam760::kFileRoot)) continue;
            logical = accountText + "/" + file.name.substr(Steam760::kFileRoot.size());
        }
        uint32_t fileAccount = 0;
        if (!LogicalPath(logical, false, metadata, fileAccount) ||
            file.timestamp > uint64_t((std::numeric_limits<int64_t>::max)()) ||
            !seen.insert(logical).second) throw Steam760Native::Error("invalid_cloud_inventory");
        if (!InPrefix(logical, prefix)) continue;
        FileInfo entry;
        entry.path = std::move(logical);
        entry.size = file.size;
        entry.modifiedTime = file.timestamp;
        files.push_back(std::move(entry));
    }
    std::sort(files.begin(), files.end(), [](const auto& left, const auto& right) {
        return left.path < right.path;
    });
    if (!initialized_.load()) throw Steam760Native::Error("steam760_provider_not_initialized");
    account_.store(account);
    return files;
}

bool Steam760Provider::ListChecked(const std::string& prefix, std::vector<FileInfo>& outFiles,
                                  bool* outComplete) {
    outFiles.clear();
    if (outComplete) *outComplete = false;
    try {
        outFiles = List(prefix);
        if (outComplete) *outComplete = true;
        return true;
    } catch (const std::runtime_error& error) {
        Failure("list", error);
        return false;
    }
}
