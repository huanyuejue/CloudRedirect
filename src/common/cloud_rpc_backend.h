#pragma once

#include "rpc_handlers.h"

#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace CloudRpc {

using Bytes = std::vector<uint8_t>;

struct Context {
    std::string steamPath;
    std::function<uint32_t()> accountId;
    std::function<void(uint32_t)> observeAccount;
    std::function<bool(uint32_t)> isManagedApp;
    std::string localStorageRoot;
};

// Steam object access belongs to the platform hook. Adapters work through these
// operations and keep the original call on its current dispatcher thread.
struct NativeAccess {
    bool (*serialize)(void*, Bytes&);
    bool (*parse)(void*, const Bytes&);
    std::optional<int32_t> (*result)(void* responseHeader, int* flags);
    bool (*writeResponse)(const CloudIntercept::RpcResult&, void* body,
                          void* header, int* flags, bool wrapper);
};

struct NativeCall {
    const char* method;
    void* requestBody;
    void* responseBody = nullptr;
    void* requestHeader = nullptr;
    void* responseHeader = nullptr;
    int* flags = nullptr;
    bool wrapper = false;
};

class Backend {
public:
    virtual ~Backend() = default;

    virtual bool IsReservedApp(uint32_t appId) const = 0;
    virtual uint32_t ExtractAppId(const char* method, const Bytes& request) const = 0;
    virtual bool Request(const NativeCall&, const NativeAccess&,
                         const std::function<bool(int*)>& original) = 0;
    virtual bool Notification(const NativeCall&, const NativeAccess&,
                              const std::function<bool()>& original) = 0;
    virtual std::optional<CloudIntercept::RpcResult> Handle(
        const char* method, uint32_t appId, uint32_t accountId,
        const std::vector<PB::Field>& fields) = 0;
    virtual void Shutdown() = 0;
};

// Repository providers use the core's existing handlers and return no override.
std::unique_ptr<Backend> CreateBackend(const std::string& provider, Context context);

} // namespace CloudRpc
