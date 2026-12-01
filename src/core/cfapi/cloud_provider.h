#pragma once

// Connects a registered sync root to an IStorageProvider:
//   FETCH_PLACEHOLDERS -> list one "folder" level and create placeholders (lazy population)
//   FETCH_DATA         -> ranged download into the placeholder (hydration), with progress
//   NOTIFY_DELETE / NOTIFY_RENAME -> confirmed at once, remote work queued
//   local new/edited files -> found by LocalChangeTracker, queued
// Queued operations live in a SQLite database and are run in order by SyncEngine, with retries
// and exponential backoff, so everything keeps working offline and catches up afterwards.
//
// The callbacks run on platform threads and must return quickly. The platform times a request
// out if the provider makes no progress for 60 seconds.
//
// The process must stay running while the folder is used: with no connected provider, opening
// a cloud-only file fails with ERROR_CLOUD_FILE_PROVIDER_NOT_RUNNING (0x8007016A).

#include <memory>
#include <string>

#include "common/result.h"
#include "storage/storage_provider.h"

namespace bf::cfapi {

struct ProviderOptions {
    size_t workerThreads = 4;  // hydration/population
    // Deleted files are moved to the bucket's ".bucketfold-trash/" and purged after this many
    // days (on connect). 0 = no trash: deletes are permanent.
    int trashRetentionDays = 30;
    std::wstring stateDbPath;  // SQLite file with sync state and the operation queue (required)
};

struct ProviderStatus {
    size_t pendingOperations = 0;
    size_t failedOperations = 0;
    bool paused = false;
    bool offline = false;    // the queue is retrying network errors
    std::string lastError;   // of the last failed attempt, empty after a success
};

class CloudProvider {
public:
    CloudProvider(std::wstring syncRootPath, std::shared_ptr<storage::IStorageProvider> storage,
                  ProviderOptions options);
    ~CloudProvider();  // disconnects
    CloudProvider(const CloudProvider&) = delete;
    CloudProvider& operator=(const CloudProvider&) = delete;

    Status Connect();
    void Disconnect();
    ProviderStatus GetStatus();
    // Retry queued operations now instead of waiting out their backoff ("Sync now").
    void RetryNow();
    void SetPaused(bool paused);
    // Tells Explorer what the provider is doing (idle / syncing / offline / error), via
    // CfUpdateSyncProviderStatus. Cheap; call periodically.
    void PublishStatus();

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

}  // namespace bf::cfapi
