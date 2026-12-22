#pragma once

#include "steam760_rpc.h"

#include <functional>
#include <optional>
#include <string_view>
#include <vector>

namespace Steam760 {

struct QueryAccess {
    bool (*serialize)(void*, std::vector<uint8_t>&);
    bool (*parse)(void*, const std::vector<uint8_t>&);
    std::function<bool(uint32_t)> managed;
    std::function<std::optional<int32_t>(void* responseHeader, int* flags)> result;
};

inline bool IsQueryMethod(std::string_view method) {
    method = method.substr(0, method.find('#'));
    return method == "Cloud.GetAppFileChangelist" ||
           method == "Cloud.GetFileDetails" ||
           method == "Cloud.ClientGetAppQuotaUsage" ||
           method == "Cloud.GetUploadServerInfo";
}

// These queries have no active-transfer state. Keep Steam's existing transport:
// a second public Steam pipe can wait for the dispatcher executing this hook.
// Other methods remain owned by the active runtime and notification adapters.
template <typename Original>
std::optional<bool> DispatchQuery(
    const char* method, void* requestBody, void* responseBody,
    void* requestHeader, void* responseHeader, int* flags,
    const QueryAccess& access, Original original) {
    if (!IsQueryMethod(method)) return std::nullopt;

    // UGC details also serve Workshop downloads. The request identifies a UGC
    // handle, not a save filename, so neither its routing nor reply is ours.
    const std::string_view name(method);
    if (name.substr(0, name.find('#')) == "Cloud.GetFileDetails") return original();

    std::vector<uint8_t> requestBytes;
    if (!requestBody || !access.serialize(requestBody, requestBytes)) return false;
    const auto request = RewriteRequest(method, requestBytes);
    if (request.status == RewriteStatus::PassThrough) return original();
    if (request.status == RewriteStatus::Invalid) return false;
    if (!access.managed(request.originalAppId)) return original();
    if (!responseBody) return false;

    std::vector<uint8_t> headerBytes, rewrittenHeader;
    if (requestHeader &&
        (!access.serialize(requestHeader, headerBytes) ||
         !RewriteRoutingHeader(headerBytes, kAppId, rewrittenHeader)))
        return false;

    struct RestoreRequest {
        void* body;
        void* header;
        int* flags;
        const QueryAccess& access;
        const std::vector<uint8_t>& bodyBytes;
        const std::vector<uint8_t>& headerBytes;
        int routing;
        bool bodyChanged = false, headerChanged = false, flagsChanged = false;

        bool Restore() {
            bool restored = true;
            if (bodyChanged) {
                restored = access.parse(body, bodyBytes);
                bodyChanged = false;
            }
            if (headerChanged) {
                restored = access.parse(header, headerBytes) && restored;
                headerChanged = false;
            }
            if (flagsChanged) {
                // The native transport's output result/error fields stay intact.
                flags[0] = routing;
                flagsChanged = false;
            }
            return restored;
        }
        ~RestoreRequest() { Restore(); }
    } restore{requestBody, requestHeader, flags, access, requestBytes, headerBytes,
              flags ? flags[0] : 0};

    restore.bodyChanged = true;
    if (!access.parse(requestBody, request.body)) return false;
    if (requestHeader && headerBytes != rewrittenHeader) {
        restore.headerChanged = true;
        if (!access.parse(requestHeader, rewrittenHeader)) return false;
    }
    if (flags) {
        restore.flagsChanged = true;
        flags[0] = kAppId;
    }

    const bool sent = original();
    const bool restored = restore.Restore();
    if (!sent || !restored) return false;
    // A transport can return true with a server error. Its response and flags
    // must reach Steam unchanged; an error is never an empty successful query.
    const auto result = access.result(responseHeader, flags);
    if (!result || *result == 0) return false;
    if (*result != 1) return true;

    std::vector<uint8_t> responseBytes, rewrittenResponse;
    std::vector<uint8_t> responseHeaderBytes, restoredResponseHeader;
    if (!access.serialize(responseBody, responseBytes) ||
        !RewriteResponse(method, request.originalAppId, responseBytes, rewrittenResponse))
        return false;
    if (responseHeader &&
        (!access.serialize(responseHeader, responseHeaderBytes) ||
         !RewriteRoutingHeader(responseHeaderBytes, request.originalAppId,
                               restoredResponseHeader)))
        return false;

    if (!access.parse(responseBody, rewrittenResponse)) return false;
    if (responseHeader && responseHeaderBytes != restoredResponseHeader &&
        !access.parse(responseHeader, restoredResponseHeader))
        return false;
    return true;
}

} // namespace Steam760
