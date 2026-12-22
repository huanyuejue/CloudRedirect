#pragma once

#include "steam760_rpc.h"

#include <optional>
#include <functional>
#include <string_view>
#include <vector>

namespace Steam760 {

struct NotificationAccess {
    bool (*serialize)(void*, std::vector<uint8_t>&);
    bool (*parse)(void*, const std::vector<uint8_t>&);
    std::function<bool(uint32_t)> managed;
    std::function<int32_t(uint32_t, const std::vector<uint8_t>&)> validateCompletion;
    std::function<void(uint32_t, const std::vector<uint8_t>&)> finishCompletion;
};

// Shared by the direct and wrapper notification hooks. Unlike yielding RPCs,
// these entry points may be called on Steam's non-yielding dispatcher thread.
template <typename Original, typename Active>
bool DispatchNotification(const char* method, void* body, void* header, int* flags,
                          const NotificationAccess& access,
                          Original original, Active active) {
    const std::string_view name(method);
    const bool completion = name == "Cloud.CompleteAppUploadBatch#1";
    if (completion || name == "Cloud.ClientConflictResolution#1" ||
        name == "Cloud.SignalAppExitSyncDone#1") {
        std::vector<uint8_t> bytes;
        if (!body || !access.serialize(body, bytes)) return false;
        const auto request = RewriteRequest(name, bytes);
        if (request.status == RewriteStatus::PassThrough) return original();
        if (request.status == RewriteStatus::Invalid) return false;
        if (!access.managed(request.originalAppId)) return original();
        if (completion) {
            const auto result = access.validateCompletion(request.originalAppId, bytes);
            if (result != 1) {
                if (flags) { flags[2] = 1; flags[3] = result; }
                return false;
            }
        }

        std::vector<uint8_t> headerBytes, rewrittenHeader;
        if (header && (!access.serialize(header, headerBytes) ||
                       !RewriteRoutingHeader(headerBytes, kAppId, rewrittenHeader)))
            return false;
        struct RestoreRequest {
            void* body;
            void* header;
            int* flags;
            const NotificationAccess& access;
            const std::vector<uint8_t>& bytes;
            const std::vector<uint8_t>& headerBytes;
            int routing;
            bool bodyChanged = false, headerChanged = false, flagsChanged = false;

            bool Restore() {
                bool restored = true;
                if (bodyChanged) {
                    restored = access.parse(body, bytes);
                    bodyChanged = false;
                }
                if (headerChanged) {
                    restored = access.parse(header, headerBytes) && restored;
                    headerChanged = false;
                }
                if (flagsChanged) {
                    flags[0] = routing;
                    flagsChanged = false;
                }
                return restored;
            }
            ~RestoreRequest() { Restore(); }
        } restore{body, header, flags, access, bytes, headerBytes, flags ? flags[0] : 0};
        restore.bodyChanged = true;
        if (!access.parse(body, request.body)) return false;
        if (header && headerBytes != rewrittenHeader) {
            restore.headerChanged = true;
            if (!access.parse(header, rewrittenHeader)) return false;
        }
        if (flags) {
            restore.flagsChanged = true;
            flags[0] = kAppId;
        }
        // Keep the existing transport and its fire-and-forget semantics. A new
        // Steam pipe here may require the same dispatcher this hook is blocking.
        const bool sent = original();
        const bool restored = restore.Restore();
        if (sent && completion) access.finishCompletion(request.originalAppId, bytes);
        return sent && restored;
    }
    const auto result = active();
    if (!result) return original();
    if (flags) { flags[2] = 1; flags[3] = *result; }
    return *result == 1;
}

} // namespace Steam760
