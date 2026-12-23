#pragma once

#include "cloud_provider.h"
#include "steam760_client.h"

#include <atomic>

// Game files use fsl/<appId>/ names. CloudRedirect's own
// metadata uses cr/<accountId>/<appId>/... in the same AppID 760 storage.
// Cloud transfer runs in the DLL through its own active Steam connection.
class Steam760Provider final : public ICloudProvider {
public:
    explicit Steam760Provider(CloudProviderView view = CloudProviderView::Repository)
        : view_(view) {}
    ~Steam760Provider() override { Shutdown(); }
    const char* Name() const override { return "Steam Cloud 760"; }
    bool RequiresSteamSession() const override { return true; }
    const char* FileLayout() const override {
        return view_ == CloudProviderView::Files ? "files" : "repository";
    }
    std::string StorageIdentity() const override {
        const auto account = account_.load();
        return account ? std::to_string(account) : std::string{};
    }
    bool Init(const std::string& configPath) override;
    void Shutdown() override;
    bool IsAuthenticated() const override { return initialized_.load(); }
    bool Upload(const std::string& path, const uint8_t* data, size_t len) override;
    bool Download(const std::string& path, std::vector<uint8_t>& outData) override;
    DownloadStatus DownloadWithStatus(const std::string& path,
                                      std::vector<uint8_t>& outData) override;
    bool Remove(const std::string& path) override;
    ExistsStatus CheckExists(const std::string& path) override;
    // List and inherited ListSubfolders throw on failure; ListChecked retains
    // the boolean contract used by synchronization and generic file operations.
    std::vector<FileInfo> List(const std::string& prefix) override;
    bool ListChecked(const std::string& prefix, std::vector<FileInfo>& outFiles,
                     bool* outComplete = nullptr) override;

private:
    std::string NativePath(const std::string& path) const;
    CloudProviderView view_;
    std::string steamPath_;
    std::atomic<bool> initialized_{false};
    std::atomic<uint32_t> account_{0};
};
