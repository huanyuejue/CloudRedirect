#pragma once

#include "cloud_rpc_backend.h"

#include <atomic>
#include <optional>

// Game-facing RPC adapter. Transfers execute in CloudRedirect and use the
// signed-in Steam client's raw UnifiedMessages transport.
namespace Steam760Runtime {

void Configure(CloudRpc::Context context);

std::optional<CloudIntercept::RpcResult> Handle(
    const char* method, uint32_t appId, uint32_t accountId,
    const std::vector<PB::Field>& fields);

// Notification hooks cannot wait for Steam IPC. Validate their local batch
// first, then release its state only after the original send accepts it.
int32_t ValidateCompletion(uint32_t appId, uint32_t accountId,
                          const std::vector<PB::Field>& fields);
void FinishCompletion(uint32_t appId, uint32_t accountId,
                      const std::vector<PB::Field>& fields);

void Shutdown();

// 760 云同一账号的上传名额会被游戏退出批次占用；账号级 stats 等 metadata
// 上传在批次清空之前重试会得到 EResult TooManyPending。这里暴露 batch 占用
// 状态，让 provider 层的短暂重试/等待能避让这批上传。
inline std::atomic<int>& ActiveGameBatchCount() {
    static std::atomic<int> count{0};
    return count;
}
inline bool HasActiveGameBatch() {
    return ActiveGameBatchCount().load(std::memory_order_acquire) > 0;
}

} // namespace Steam760Runtime
