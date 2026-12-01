#pragma once

// Runs every enabled profile as its own sync root: own folder, own registration
// ("Bucketfold!<SID>!<profile id>"), own state database and queue. A profile that fails to
// mount (no keys, bad endpoint) is reported and does not stop the others.

#include <atomic>
#include <condition_variable>
#include <functional>
#include <map>
#include <thread>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include "common/result.h"
#include "config/config.h"
#include "config/credentials.h"
#include "core/cfapi/cloud_provider.h"
#include "storage/storage_provider.h"

namespace bf {

// Creates the storage backend for a profile (S3, or the in-memory demo). Keys are empty for
// demo profiles.
using StorageFactory =
    std::function<Result<std::shared_ptr<storage::IStorageProvider>>(const config::Profile&, const config::S3Keys&)>;

struct MountState {
    config::Profile profile;
    std::wstring localPath;
    bool mounted = false;
    std::string error;  // why it is not mounted
    cfapi::ProviderStatus status;
};

class MountManager {
public:
    explicit MountManager(StorageFactory factory) : factory_(std::move(factory)) {}
    ~MountManager();

    // Mounts every enabled profile; returns how many are mounted.
    size_t MountAll(const config::AppConfig& config);
    Status Mount(const config::Profile& profile);
    void Unmount(const std::string& profileId);
    void UnmountAll();

    std::vector<MountState> States();
    void RetryNow();  // all mounts: retry queued operations now
    void SetPaused(bool paused);  // all mounts, including ones mounted later
    bool IsPaused() const { return paused_; }

    // --- shared with the CLI (profile add/remove)
    static std::wstring LocalPathFor(const config::Profile& profile);  // resolves the default
    static std::wstring SyncRootIdFor(const config::Profile& profile);
    static std::wstring DisplayNameFor(const config::Profile& profile);
    static std::wstring StateDbPathFor(const config::Profile& profile);
    static std::wstring DataDirectory();  // %LOCALAPPDATA%\Bucketfold
    // Registers (if needed) the sync root for a profile, creating its folder.
    static Status EnsureRegistered(const config::Profile& profile);
    // Unregisters the sync root and deletes the state DB. The folder and keys are left alone.
    static Status Forget(const config::Profile& profile);

private:
    struct Mount_ {
        config::Profile profile;
        std::unique_ptr<cfapi::CloudProvider> provider;
        std::string error;
    };
    void StatusLoop();

    StorageFactory factory_;
    std::mutex mutex_;
    std::map<std::string, Mount_> mounts_;
    std::atomic<bool> paused_{false};
    // Publishes each provider's status to Explorer every 2 s.
    std::thread statusThread_;
    std::condition_variable statusCv_;
    bool stopping_ = false;
};

}  // namespace bf
