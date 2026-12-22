#include "cloud_rpc_backend.h"

#include "steam760_notifications.h"
#include "steam760_queries.h"
#include "steam760_runtime.h"

#include <utility>

namespace CloudRpc {
namespace {

constexpr uint32_t kHeaderSteamId = 1;

class Steam760Backend final : public Backend {
public:
    explicit Steam760Backend(Context context) : context_(std::move(context)) {
        Steam760Runtime::Configure(context_);
    }

    bool IsReservedApp(uint32_t appId) const override {
        return appId == Steam760::kAppId;
    }

    uint32_t ExtractAppId(const char* method, const Bytes& request) const override {
        return Steam760::RewriteRequest(method, request).originalAppId;
    }

    bool Request(const NativeCall& call, const NativeAccess& access,
                 const std::function<bool(int*)>& original) override {
        // Direct calls without caller-owned result flags still need the native
        // query result. Other passthroughs retain the original null pointer.
        int temporaryFlags[68]{};
        int* queryFlags = !call.wrapper && !call.flags ? temporaryFlags : call.flags;
        const Steam760::QueryAccess queryAccess{
            access.serialize, access.parse, context_.isManagedApp, access.result};
        const auto query = Steam760::DispatchQuery(
            call.method, call.requestBody, call.responseBody, call.requestHeader,
            call.responseHeader, queryFlags, queryAccess,
            [&] { return original(queryFlags); });
        if (query) return *query;

        const auto result = Active(call, access);
        if (!result) return original(call.flags);
        return access.writeResponse(*result, call.responseBody, call.responseHeader,
                                    call.flags, call.wrapper);
    }

    bool Notification(const NativeCall& call, const NativeAccess& access,
                      const std::function<bool()>& original) override {
        uint32_t account = context_.accountId();
        // Notifications can arrive before the account has been observed from an
        // active request; trust the wrapper header's SteamID low word when present.
        if (call.requestHeader) {
            Bytes headerBytes;
            if (access.serialize(call.requestHeader, headerBytes)) {
                const auto headerFields = PB::Parse(headerBytes.data(), headerBytes.size());
                if (const auto* sid = PB::FindField(headerFields, kHeaderSteamId))
                    account = static_cast<uint32_t>(sid->varintVal);
            }
        }
        const Steam760::NotificationAccess notificationAccess{
            access.serialize, access.parse, context_.isManagedApp,
            [account](uint32_t app, const Bytes& bytes) {
                return Steam760Runtime::ValidateCompletion(
                    app, account, PB::Parse(bytes.data(), bytes.size()));
            },
            [account](uint32_t app, const Bytes& bytes) {
                Steam760Runtime::FinishCompletion(
                    app, account, PB::Parse(bytes.data(), bytes.size()));
            }};
        return Steam760::DispatchNotification(
            call.method, call.requestBody, call.requestHeader, call.flags,
            notificationAccess, original, [&]() -> std::optional<int32_t> {
                const auto result = Active(call, access);
                return result ? std::optional<int32_t>(result->eresult) : std::nullopt;
            });
    }

    std::optional<CloudIntercept::RpcResult> Handle(
        const char* method, uint32_t appId, uint32_t accountId,
        const std::vector<PB::Field>& fields) override {
        return Steam760Runtime::Handle(method, appId, accountId, fields);
    }

    void Shutdown() override { Steam760Runtime::Shutdown(); }

private:
    std::optional<CloudIntercept::RpcResult> Active(
        const NativeCall& call, const NativeAccess& access) const {
        Bytes bytes;
        if (!call.requestBody || !access.serialize(call.requestBody, bytes))
            return std::nullopt;
        const auto request = Steam760::RewriteRequest(call.method, bytes);
        if (!request.originalAppId || IsReservedApp(request.originalAppId) ||
            !context_.isManagedApp(request.originalAppId)) return std::nullopt;

        uint32_t account = context_.accountId();
        if (call.requestHeader) {
            Bytes headerBytes;
            if (!access.serialize(call.requestHeader, headerBytes))
                return CloudIntercept::RpcResult(PB::Writer(), CloudIntercept::kEResultFail);
            const auto fields = PB::Parse(headerBytes.data(), headerBytes.size());
            if (const auto* sid = PB::FindField(fields, kHeaderSteamId))
                account = static_cast<uint32_t>(sid->varintVal);
        }
        return Steam760Runtime::Handle(call.method, request.originalAppId, account,
                                       PB::Parse(bytes.data(), bytes.size()));
    }

    Context context_;
};

} // namespace

std::unique_ptr<Backend> CreateBackend(const std::string& provider, Context context) {
    if (provider == "steam760")
        return std::make_unique<Steam760Backend>(std::move(context));
    return nullptr;
}

} // namespace CloudRpc
