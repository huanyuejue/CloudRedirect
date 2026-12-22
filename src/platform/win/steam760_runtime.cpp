#include "steam760_runtime.h"

#include "coop_yield.h"
#include <Windows.h>
#include <bcrypt.h>
#include "file_util.h"
#include "http_server.h"
#include "log.h"
#include "steam760_client.h"
#include "steam760_rpc.h"

#include <atomic>
#include <algorithm>
#include <chrono>
#include <charconv>
#include <filesystem>
#include <future>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <string_view>
#include <tuple>

namespace Steam760Runtime {
namespace {

using CloudIntercept::RpcResult;
using Bytes = std::vector<uint8_t>;
using FileKey = std::tuple<uint32_t, uint32_t, std::string>;
using AppKey = std::pair<uint32_t, uint32_t>;
using SharedUploadKey = std::tuple<FileKey, bool, Bytes>;

constexpr auto kBeginHttpUpload = "Cloud.BeginHTTPUpload#1";
constexpr auto kCommitHttpUpload = "Cloud.CommitHTTPUpload#1";

bool IsCommitMethod(std::string_view method) {
    return method == CloudIntercept::RPC_COMMIT_UPLOAD || method == kCommitHttpUpload;
}

struct UploadState {
    uint64_t id;
    Bytes sha;
    uint64_t batchId;
    bool committing = false;
};

struct PendingUpload {
    UploadState state;
    std::string transferHandle;
    uint64_t rawSize = 0;
    uint64_t timestamp = 0;
    uint32_t platforms = 0xffffffff;
};

struct UploadBatch {
    uint64_t id = 0;
    std::set<std::string> failures;
};

struct UploadCommit {
    FileKey key;
    uint64_t id;
    bool http;
};

std::mutex stateMutex;
std::map<FileKey, PendingUpload> uploads;
std::map<SharedUploadKey, std::chrono::steady_clock::time_point> sharedUploads;
std::map<FileKey, UploadState> httpUploads;
std::map<AppKey, UploadBatch> batches;
std::atomic<uint64_t> sequence{0};
std::atomic<uint64_t> generation{0};
std::atomic<std::shared_ptr<const CloudRpc::Context>> runtimeContext;

bool HasReparsePoint(const std::filesystem::path& path) {
    const auto longPath = FileUtil::LongPath(path);
    const DWORD attributes = GetFileAttributesW(longPath.c_str());
    return attributes == INVALID_FILE_ATTRIBUTES ||
           (attributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0;
}

bool IsDirectoryWithoutReparsePoint(const std::filesystem::path& path) {
    std::error_code error;
    const auto status = std::filesystem::symlink_status(path, error);
    return !error && std::filesystem::is_directory(status) && !HasReparsePoint(path);
}

bool IsRegularFileWithoutReparsePoint(const std::filesystem::path& path) {
    std::error_code error;
    const auto status = std::filesystem::symlink_status(path, error);
    return !error && std::filesystem::is_regular_file(status) && !HasReparsePoint(path);
}

bool IsNumericIdDirectory(const std::filesystem::path& path) {
    const auto name = FileUtil::PathToUtf8(path.filename());
    uint32_t id = 0;
    const auto parsed = std::from_chars(name.data(), name.data() + name.size(), id);
    return parsed.ec == std::errc{} && parsed.ptr == name.data() + name.size() &&
        id != 0 && name.front() != '0' && IsDirectoryWithoutReparsePoint(path);
}

// Previous listener URLs no longer serve these provider-owned download files.
// Keep upload data and game saves outside this exact cache-file pattern intact.
void RemoveOldDownloadCache(const std::string& localStorageRoot) {
    const auto root = FileUtil::Utf8ToPath(localStorageRoot);
    if (!IsDirectoryWithoutReparsePoint(root)) return;
    std::error_code accountError;
    for (std::filesystem::directory_iterator accounts(root, accountError), end;
         !accountError && accounts != end; accounts.increment(accountError)) {
        if (!IsNumericIdDirectory(accounts->path())) continue;
        std::error_code appError;
        for (std::filesystem::directory_iterator apps(accounts->path(), appError);
             !appError && apps != end; apps.increment(appError)) {
            if (!IsNumericIdDirectory(apps->path())) continue;
            const auto cache = apps->path() / "__steam760";
            if (!IsDirectoryWithoutReparsePoint(cache)) continue;
            std::error_code fileError;
            for (std::filesystem::directory_iterator files(cache, fileError);
                 !fileError && files != end; files.increment(fileError)) {
                constexpr std::string_view prefix = "download-";
                const auto name = FileUtil::PathToUtf8(files->path().filename());
                if (!name.starts_with(prefix) || name.size() != prefix.size() + 40 ||
                    !std::all_of(name.begin() + prefix.size(), name.end(), [](char ch) {
                        return (ch >= '0' && ch <= '9') || (ch >= 'a' && ch <= 'f');
                    }) || !IsRegularFileWithoutReparsePoint(files->path())) continue;
                std::error_code removeError;
                std::filesystem::remove(files->path(), removeError);
            }
        }
    }
}

const PB::Field* LastField(const std::vector<PB::Field>& fields, uint32_t number) {
    for (auto it = fields.rbegin(); it != fields.rend(); ++it)
        if (it->fieldNum == number) return &*it;
    return nullptr;
}

Bytes Sha1(const Bytes& bytes) {
    BCRYPT_ALG_HANDLE algorithm = nullptr;
    if (BCryptOpenAlgorithmProvider(&algorithm, BCRYPT_SHA1_ALGORITHM, nullptr, 0) < 0)
        throw Steam760Native::Error("cloud_hash_failed");
    Bytes result(20);
    const auto status = BCryptHash(algorithm, nullptr, 0,
        bytes.empty() ? nullptr : const_cast<uint8_t*>(bytes.data()),
        static_cast<ULONG>(bytes.size()), result.data(), static_cast<ULONG>(result.size()));
    BCryptCloseAlgorithmProvider(algorithm, 0);
    if (status < 0) throw Steam760Native::Error("cloud_hash_failed");
    return result;
}

PB::Writer CopyFields(const std::vector<PB::Field>& fields) {
    PB::Writer writer;
    for (const auto& field : fields) {
        switch (field.wireType) {
        case PB::Varint: writer.WriteVarint(field.fieldNum, field.varintVal); break;
        case PB::Fixed64: writer.WriteFixed64(field.fieldNum, field.varintVal); break;
        case PB::Fixed32: writer.WriteFixed32(field.fieldNum, static_cast<uint32_t>(field.varintVal)); break;
        case PB::LengthDelimited: writer.WriteBytes(field.fieldNum, field.data, field.dataLen); break;
        }
    }
    return writer;
}

uint64_t Number(const std::vector<PB::Field>& fields, uint32_t number, uint64_t missing = 0) {
    const auto* field = LastField(fields, number);
    if (!field) return missing;
    if (field->wireType != PB::Varint)
        throw Steam760Native::Error("invalid_cloud_number", 8);
    return field->varintVal;
}

Bytes Binary(const std::vector<PB::Field>& fields, uint32_t number) {
    const auto* field = LastField(fields, number);
    if (!field) return {};
    if (field->wireType != PB::LengthDelimited)
        throw Steam760Native::Error("invalid_cloud_bytes", 8);
    return {field->data, field->data + field->dataLen};
}

std::string Filename(const std::vector<PB::Field>& fields, uint32_t number) {
    const auto bytes = Binary(fields, number);
    const std::string filename(bytes.begin(), bytes.end());
    if (filename.empty() || filename.front() == '/' || filename.find('\0') != filename.npos)
        throw Steam760Native::Error("invalid_cloud_filename", 8);
    return filename;
}

std::string NativeName(uint32_t appId, const std::string& name) {
    return std::string(Steam760::kFileRoot) + std::to_string(appId) + "/" + name;
}

std::string Hex(const Bytes& bytes) {
    static constexpr char digits[] = "0123456789abcdef";
    std::string text;
    text.reserve(bytes.size() * 2);
    for (const auto byte : bytes) {
        text.push_back(digits[byte >> 4]);
        text.push_back(digits[byte & 15]);
    }
    return text;
}

void CheckGeneration(uint64_t current) {
    if (generation.load(std::memory_order_acquire) != current)
        throw Steam760Native::Error("steam760_runtime_closed");
}

uint64_t BatchIdLocked(const AppKey& key, uint64_t requested) {
    const auto found = batches.find(key);
    const auto active = found == batches.end() ? 0 : found->second.id;
    if (requested && requested != active)
        throw Steam760Native::Error("steam760_batch_mismatch", 8);
    return active;
}

uint64_t BatchId(const AppKey& key, uint64_t requested) {
    std::lock_guard lock(stateMutex);
    return BatchIdLocked(key, requested);
}

void RememberSharedUpload(uint32_t account, uint32_t appId, bool http,
                          const std::vector<PB::Field>& fields) {
    if (!account) return;
    const auto* filename = LastField(fields, http ? 3 : 6);
    if (!filename || filename->wireType != PB::LengthDelimited || !filename->dataLen) return;
    const auto* sha = LastField(fields, 4);
    Bytes digest;
    if (sha && sha->wireType == PB::LengthDelimited)
        digest.assign(sha->data, sha->data + sha->dataLen);
    const std::string name(reinterpret_cast<const char*>(filename->data), filename->dataLen);
    const auto now = std::chrono::steady_clock::now();
    std::lock_guard lock(stateMutex);
    // A native commit can pass through several hooks and be retried. Keep the
    // begin's ownership briefly because the plugin does not see its outcome.
    std::erase_if(sharedUploads, [now](const auto& entry) {
        return entry.second <= now;
    });
    sharedUploads.insert_or_assign({FileKey{account, appId, name}, http, std::move(digest)},
                                   now + std::chrono::minutes(15));
}

// A successful private begin takes ownership of its new commit. A later shared
// begin can still claim native routing, including across nested hooks/retries.
// Caller holds stateMutex alongside registration of the private upload.
void ForgetSharedUpload(const FileKey& key, bool http, const Bytes& sha) {
    std::erase_if(sharedUploads, [&](const auto& entry) {
        const auto& [file, sharedHttp, digest] = entry.first;
        return file == key && sharedHttp == http && (digest.empty() || digest == sha);
    });
}

std::optional<UploadCommit> FindUploadCommit(uint32_t account, uint32_t appId, bool http,
                                            const std::vector<PB::Field>& fields) {
    if (!account) return std::nullopt;
    const auto* filename = LastField(fields, 4);
    const auto* digest = LastField(fields, 3);
    if (!filename || filename->wireType != PB::LengthDelimited ||
        (digest && digest->wireType != PB::LengthDelimited)) return std::nullopt;
    const std::string name(reinterpret_cast<const char*>(filename->data), filename->dataLen);
    const auto sha = Binary(fields, 3);
    FileKey key{account, appId, name};
    std::lock_guard lock(stateMutex);
    const UploadState* state = nullptr;
    if (http) {
        const auto found = httpUploads.find(key);
        if (found != httpUploads.end()) state = &found->second;
    } else {
        const auto found = uploads.find(key);
        if (found != uploads.end()) state = &found->second.state;
    }
    if (!state || state->sha != sha) return std::nullopt;

    const auto now = std::chrono::steady_clock::now();
    const auto isShared = [&](const Bytes& digest) {
        const auto found = sharedUploads.find({key, http, digest});
        return found != sharedUploads.end() && found->second > now;
    };
    // Commit has no sharing flag. An identical outstanding shared upload
    // takes priority over a local save with the same filename and hash.
    if (isShared(sha) || (!sha.empty() && isShared({}))) return std::nullopt;
    return UploadCommit{std::move(key), state->id, http};
}

void ClaimUpload(UploadState& state, uint64_t id) {
    if (state.id != id) throw Steam760Native::Error("cloud_upload_not_started", 8);
    if (state.committing) throw Steam760Native::Error("cloud_upload_in_progress", 10);
    state.committing = true;
}

void RecordFileOutcome(const AppKey& key, uint64_t id, const std::string& name, bool succeeded) {
    if (!id) return;
    std::lock_guard lock(stateMutex);
    const auto found = batches.find(key);
    if (found == batches.end() || found->second.id != id) return;
    if (succeeded) found->second.failures.erase(name);
    else found->second.failures.insert(name);
}

void ValidateBatchCompletion(const AppKey& key, const std::vector<PB::Field>& fields,
                             bool requireUploadsSettled = true) {
    const auto requested = Number(fields, 2);
    std::lock_guard lock(stateMutex);
    const auto found = batches.find(key);
    if (!requested || found == batches.end() || found->second.id != requested)
        throw Steam760Native::Error("steam760_batch_mismatch", 8);
    if (Number(fields, 3, 1) != 1) return;
    const auto inBatch = [&](const FileKey& file, const UploadState& state) {
        return std::get<0>(file) == key.first && std::get<1>(file) == key.second &&
               state.batchId == requested;
    };
    size_t pending = 0;
    for (const auto& entry : uploads)
        if (inBatch(entry.first, entry.second.state)) ++pending;
    for (const auto& entry : httpUploads)
        if (inBatch(entry.first, entry.second)) ++pending;
    if (!found->second.failures.empty() || (requireUploadsSettled && pending)) {
        LOG("[Steam760] Batch completion app=%u batch=%llu rejected: %zu failed file(s), %zu pending upload(s)",
            key.second, requested, found->second.failures.size(), pending);
        throw Steam760Native::Error("cloud_batch_incomplete");
    }
}

void FinishBatch(const AppKey& key, uint64_t batchId) {
    std::vector<std::string> cleanup;
    {
        std::lock_guard lock(stateMutex);
        const auto found = batches.find(key);
        if (found != batches.end() && found->second.id == batchId) {
            batches.erase(found);
            ActiveGameBatchCount().fetch_sub(1, std::memory_order_acq_rel);
        }
        for (auto it = uploads.begin(); it != uploads.end();) {
            if (std::get<0>(it->first) == key.first && std::get<1>(it->first) == key.second &&
                it->second.state.batchId == batchId) {
                cleanup.push_back(it->second.transferHandle);
                it = uploads.erase(it);
            } else ++it;
        }
        for (auto it = httpUploads.begin(); it != httpUploads.end();) {
            if (std::get<0>(it->first) == key.first && std::get<1>(it->first) == key.second &&
                it->second.batchId == batchId) it = httpUploads.erase(it);
            else ++it;
        }
    }
    for (const auto& handle : cleanup)
        HttpServer::ReleaseTransfer(handle);
}

RpcResult BeginUpload(uint32_t account, uint32_t appId,
                      const std::vector<PB::Field>& fields, uint64_t current) {
    const auto name = Filename(fields, 6);
    const auto sha = Binary(fields, 4);
    const auto wireSize = Number(fields, 2);
    const auto rawSize = Number(fields, 3, wireSize);
    const auto timestamp = Number(fields, 5);
    const auto platforms = Number(fields, 7, 0xffffffff);
    if (sha.size() != 20 || wireSize > 64 * 1024 * 1024 || rawSize > 64 * 1024 * 1024)
        throw Steam760Native::Error("invalid_cloud_upload", 8);
    if (platforms > 0xffffffff) throw Steam760Native::Error("invalid_cloud_upload", 8);
    const auto port = HttpServer::GetPort();
    if (!port) throw Steam760Native::Error("cloud_http_server_unavailable");
    const FileKey key{account, appId, name};
    const auto id = ++sequence;
    std::lock_guard lock(stateMutex);
    CheckGeneration(current);
    const auto batch = BatchIdLocked({account, appId}, Number(fields, 13));
    if (uploads.contains(key)) throw Steam760Native::Error("cloud_upload_in_progress", 10);
    const auto transfer = HttpServer::PrepareUpload(wireSize != rawSize);
    if (!transfer) throw Steam760Native::Error("cloud_http_server_unavailable");
    struct Reservation {
        const std::string& handle;
        bool retained = false;
        ~Reservation() { if (!retained) HttpServer::ReleaseTransfer(handle); }
    } reservation{transfer->handle};
    PB::Writer block;
    block.WriteString(1, "127.0.0.1:" + std::to_string(port));
    block.WriteString(2, transfer->path);
    block.WriteVarint(3, 0);
    block.WriteVarint(4, 4);
    block.WriteVarint(6, 0);
    block.WriteVarint(7, wireSize);
    PB::Writer response;
    response.WriteVarint(1, 0);
    response.WriteSubmessage(2, block);
    uploads.emplace(key, PendingUpload{{id, sha, batch}, transfer->handle, rawSize, timestamp,
                                       static_cast<uint32_t>(platforms)});
    ForgetSharedUpload(key, false, sha);
    reservation.retained = true;
    return response;
}

RpcResult CommitUpload(Steam760Native::Client& client, const UploadCommit& commit,
                       const std::vector<PB::Field>& fields, uint64_t current) {
    const auto& [account, appId, name] = commit.key;
    PendingUpload pending{};
    {
        std::lock_guard lock(stateMutex);
        const auto found = uploads.find(commit.key);
        if (found == uploads.end()) throw Steam760Native::Error("cloud_upload_not_started", 8);
        ClaimUpload(found->second.state, commit.id);
        pending = found->second;
    }
    struct Cleanup {
        const UploadCommit& commit;
        const std::string& transferHandle;
        ~Cleanup() {
            HttpServer::ReleaseTransfer(transferHandle);
            std::lock_guard lock(stateMutex);
            const auto found = uploads.find(commit.key);
            if (found != uploads.end() && found->second.state.id == commit.id)
                uploads.erase(found);
        }
    } cleanup{commit, pending.transferHandle};
    bool committed = false;
    try {
        Bytes bytes;
        if (!Number(fields, 1) || !HttpServer::ReadUpload(pending.transferHandle, bytes))
            throw Steam760Native::Error("cloud_upload_transfer_failed");
        if (bytes.size() != pending.rawSize || Sha1(bytes) != pending.state.sha)
            throw Steam760Native::Error("cloud_upload_verification_failed");
        CheckGeneration(current);
        committed = client.WriteGame(NativeName(appId, name), bytes, pending.timestamp,
                                     pending.platforms, pending.state.batchId);
    } catch (const Steam760Native::Error& error) {
        LOG("[Steam760] Upload failed app=%u file=%s batch=%llu: %s (eresult=%d)",
            appId, name.c_str(), static_cast<unsigned long long>(pending.state.batchId),
            error.what(), error.result);
        RecordFileOutcome({account, appId}, pending.state.batchId, name, false);
        throw;
    } catch (...) {
        RecordFileOutcome({account, appId}, pending.state.batchId, name, false);
        throw;
    }
    RecordFileOutcome({account, appId}, pending.state.batchId, name, committed);
    PB::Writer response;
    response.WriteVarint(1, committed);
    return response;
}

RpcResult RestoreResponse(std::string_view method, uint32_t appId, const Bytes& response) {
    Bytes restored;
    if (!Steam760::RewriteResponse(method, appId, response, restored))
        throw Steam760Native::Error("invalid_cloud_response");
    return CopyFields(PB::Parse(restored.data(), restored.size()));
}

RpcResult BeginHttpUpload(Steam760Native::Client& client, uint32_t account, uint32_t appId,
                          const std::vector<PB::Field>& fields, const Bytes& rewritten,
                          uint64_t current) {
    const auto name = Filename(fields, 3);
    auto sha = Binary(fields, 4);
    const auto batch = Number(fields, 9);
    const auto reply = client.Call(kBeginHttpUpload, rewritten);
    auto result = RestoreResponse(kBeginHttpUpload, appId, reply);

    std::lock_guard lock(stateMutex);
    CheckGeneration(current);
    if (batch) BatchIdLocked({account, appId}, batch);
    const auto uploaded = httpUploads.insert_or_assign({account, appId, name},
        UploadState{++sequence, std::move(sha), batch}).first;
    ForgetSharedUpload(uploaded->first, true, uploaded->second.sha);
    return result;
}

RpcResult CommitHttpUpload(Steam760Native::Client& client, const UploadCommit& commit,
                           const std::vector<PB::Field>& fields, const Bytes& rewritten,
                           uint64_t current) {
    {
        std::lock_guard lock(stateMutex);
        const auto found = httpUploads.find(commit.key);
        if (found == httpUploads.end()) throw Steam760Native::Error("cloud_upload_not_started", 8);
        ClaimUpload(found->second, commit.id);
    }
    struct Cleanup {
        const UploadCommit& commit;
        bool finished = false;
        ~Cleanup() {
            std::lock_guard lock(stateMutex);
            const auto found = httpUploads.find(commit.key);
            if (found == httpUploads.end() || found->second.id != commit.id) return;
            if (finished) httpUploads.erase(found);
            else found->second.committing = false;
        }
    } cleanup{commit};
    const auto response = client.Call(kCommitHttpUpload, rewritten);
    CheckGeneration(current);
    auto result = RestoreResponse(kCommitHttpUpload, std::get<1>(commit.key), response);
    cleanup.finished = !Number(fields, 1) || Number(PB::Parse(response.data(), response.size()), 1);
    return result;
}

RpcResult Download(Steam760Native::Client& client, uint32_t account, uint32_t appId,
                   const std::vector<PB::Field>& fields, uint64_t current) {
    const auto name = Filename(fields, 2);
    Bytes bytes;
    Steam760Native::File metadata;
    if (!client.Read(NativeName(appId, name), bytes, &metadata))
        throw Steam760Native::Error("cloud_download_failed");
    CheckGeneration(current);
    const auto sha = metadata.sha;
    if (sha.size() != 20) throw Steam760Native::Error("cloud_hash_failed");
    const auto port = HttpServer::GetPort();
    if (!port) throw Steam760Native::Error("cloud_download_cache_failed");
    const auto cacheKey = std::to_string(account) + "/" + std::to_string(appId) + "/" + Hex(sha);
    const auto transfer = HttpServer::PublishDownload(cacheKey, bytes, std::chrono::minutes(15));
    if (!transfer) throw Steam760Native::Error("cloud_download_cache_failed");
    CheckGeneration(current);
    PB::Writer response;
    response.WriteVarint(1, appId);
    response.WriteVarint(2, bytes.size());
    response.WriteVarint(3, bytes.size());
    response.WriteBytes(4, sha.data(), sha.size());
    response.WriteVarint(5, metadata.timestamp);
    response.WriteVarint(6, 0);
    response.WriteString(7, "127.0.0.1:" + std::to_string(port));
    response.WriteString(8, transfer->path);
    response.WriteVarint(9, 0);
    response.WriteVarint(11, 0);
    return response;
}

RpcResult Run(const CloudRpc::Context& context, const std::string& method,
              uint32_t appId, uint32_t expectedAccount,
              const Bytes& request, const Bytes& rewritten, uint64_t current,
              const std::optional<UploadCommit>& commit) {
    Steam760Native::Client client(context.steamPath);
    const auto account = client.AccountId();
    if (!account || (expectedAccount && expectedAccount != account))
        throw Steam760Native::Error("steam_account_mismatch", 5);
    if (!expectedAccount) context.observeAccount(account);
    CheckGeneration(current);
    const auto fields = PB::Parse(request.data(), request.size());
    if (commit) {
        if (commit->http) return CommitHttpUpload(client, *commit, fields, rewritten, current);
        return CommitUpload(client, *commit, fields, current);
    }
    if (method == CloudIntercept::RPC_BEGIN_UPLOAD) return BeginUpload(account, appId, fields, current);
    if (method == kBeginHttpUpload) return BeginHttpUpload(client, account, appId, fields, rewritten, current);
    if (method == CloudIntercept::RPC_FILE_DOWNLOAD) return Download(client, account, appId, fields, current);
    if (method == CloudIntercept::RPC_DELETE_FILE) {
        const auto name = Filename(fields, 2);
        const auto batch = BatchId({account, appId}, Number(fields, 4));
        bool removed = false;
        try {
            removed = client.Delete(NativeName(appId, name), batch);
        } catch (...) {
            RecordFileOutcome({account, appId}, batch, name, false);
            throw;
        }
        RecordFileOutcome({account, appId}, batch, name, removed);
        if (!removed) throw Steam760Native::Error("cloud_delete_failed");
        return PB::Writer();
    }

    const AppKey key{account, appId};
    const bool beginBatch = method == CloudIntercept::RPC_BEGIN_BATCH;
    const bool completeBatch = method == CloudIntercept::RPC_COMPLETE_BATCH ||
                               method == "Cloud.CompleteAppUploadBatch#1";
    // CompleteAppUploadBatchBlocking is a wait-for-uploads barrier: Steam sends
    // it while transfers are still in flight. Only the non-blocking completion
    // notification requires locally settled uploads.
    if (completeBatch)
        ValidateBatchCompletion(key, fields, method != CloudIntercept::RPC_COMPLETE_BATCH);
    if (method == CloudIntercept::RPC_EXIT_SYNC || method == CloudIntercept::RPC_CONFLICT ||
        method == CloudIntercept::RPC_TRANSFER_REPORT) {
        if (!client.Notify(method.c_str(), rewritten))
            throw Steam760Native::Error("cloud_notification_failed");
        return PB::Writer();
    }
    const char* serverMethod = completeBatch ? CloudIntercept::RPC_COMPLETE_BATCH : method.c_str();
    const auto response = client.Call(serverMethod, rewritten);
    CheckGeneration(current);
    if (beginBatch) {
        const auto responseFields = PB::Parse(response.data(), response.size());
        const auto id = Number(responseFields, 1);
        if (!id) throw Steam760Native::Error("invalid_cloud_batch");
        std::lock_guard lock(stateMutex);
        CheckGeneration(current);
        if (!batches.contains(key))
            ActiveGameBatchCount().fetch_add(1, std::memory_order_acq_rel);
        batches[key] = UploadBatch{id, {}};
    } else if (completeBatch) FinishBatch(key, Number(fields, 2));
    return RestoreResponse(method, appId, response);
}

} // namespace

void Configure(CloudRpc::Context context) {
    RemoveOldDownloadCache(context.localStorageRoot);
    runtimeContext.store(std::make_shared<const CloudRpc::Context>(std::move(context)),
                         std::memory_order_release);
}

int32_t ValidateCompletion(uint32_t appId, uint32_t accountId,
                          const std::vector<PB::Field>& fields) {
    try {
        ValidateBatchCompletion({accountId, appId}, fields);
        return CloudIntercept::kEResultOK;
    } catch (const Steam760Native::Error& error) {
        LOG("[Steam760] Completion notification app=%u rejected: %s", appId, error.what());
        return error.result;
    }
}

void FinishCompletion(uint32_t appId, uint32_t accountId,
                      const std::vector<PB::Field>& fields) {
    FinishBatch({accountId, appId}, Number(fields, 2));
}

std::optional<RpcResult> Handle(const char* method, uint32_t appId, uint32_t accountId,
                              const std::vector<PB::Field>& fields) {
    const auto context = runtimeContext.load(std::memory_order_acquire);
    if (!context || !method || appId == 0 || appId == Steam760::kAppId ||
        !context->isManagedApp(appId))
        return std::nullopt;
    const auto request = CopyFields(fields).Data();
    auto candidate = Steam760::RewriteRequest(method, request);
    const std::string_view name(method);
    const auto base = name.substr(0, name.find('#'));
    if ((base == "Cloud.ClientBeginFileUpload" || base == "Cloud.ClientCommitFileUpload" ||
         base == "Cloud.BeginHTTPUpload" || base == "Cloud.CommitHTTPUpload") &&
        name != CloudIntercept::RPC_BEGIN_UPLOAD && name != kBeginHttpUpload && !IsCommitMethod(name))
        return std::nullopt;
    if (candidate.status == Steam760::RewriteStatus::PassThrough) {
        if (candidate.sharedUpload && candidate.originalAppId == appId) {
            RememberSharedUpload(accountId ? accountId : context->accountId(),
                                 appId, name == kBeginHttpUpload, fields);
        }
        return std::nullopt;
    }
    if (candidate.status == Steam760::RewriteStatus::Invalid)
        return RpcResult(PB::Writer(), 8);
    if (candidate.originalAppId != appId) return std::nullopt;

    std::optional<UploadCommit> commit;
    if (IsCommitMethod(name)) {
        const auto account = accountId ? accountId : context->accountId();
        commit = FindUploadCommit(account, appId, name == kCommitHttpUpload, fields);
        if (!commit) return std::nullopt;
        accountId = account;
    }
    const auto current = generation.load(std::memory_order_acquire);
    // A yielding Steam hook must keep its network thread available while HTTP
    // and UnifiedMessages requests run on this operation's own worker.
    std::shared_ptr<std::future<RpcResult>> future;
    try {
        future = std::make_shared<std::future<RpcResult>>(std::async(std::launch::async,
            [context, name = std::string(name), appId, accountId, request,
             rewritten = std::move(candidate.body), current, commit = std::move(commit)]() {
                try {
                    return Run(*context, name, appId, accountId, request, rewritten, current, commit);
                } catch (const Steam760Native::Error& error) {
                    LOG("[Steam760] Active %s app=%u failed: %s", name.c_str(), appId, error.what());
                    return RpcResult(PB::Writer(), error.result);
                } catch (const std::exception& error) {
                    LOG("[Steam760] Active %s app=%u failed: %s", name.c_str(), appId, error.what());
                    return RpcResult(PB::Writer(), CloudIntercept::kEResultFail);
                }
            }));
    } catch (const std::exception& error) {
        // std::async can fail to start an OS thread; never let that escape into Steam's hook.
        LOG("[Steam760] Active %s app=%u worker start failed: %s", method, appId, error.what());
        return RpcResult(PB::Writer(), CloudIntercept::kEResultFail);
    }
    CoopYield::PumpUntil([future] {
        return future->wait_for(std::chrono::milliseconds(0)) == std::future_status::ready;
    });
    return future->get();
}

void Shutdown() {
    std::lock_guard lock(stateMutex);
    generation.fetch_add(1, std::memory_order_acq_rel);
    for (const auto& [key, pending] : uploads)
        HttpServer::ReleaseTransfer(pending.transferHandle);
    uploads.clear();
    httpUploads.clear();
    sharedUploads.clear();
    batches.clear();
    ActiveGameBatchCount().store(0, std::memory_order_release);
    runtimeContext.store(nullptr, std::memory_order_release);
}

} // namespace Steam760Runtime
