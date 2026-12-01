#pragma once

// Connects a registered sync root to an IStorageProvider and serves the Cloud Files callbacks:
//   FETCH_PLACEHOLDERS -> list one "folder" level and create placeholders (lazy population)
//   FETCH_DATA         -> ranged download into the placeholder (hydration), with progress
//   CANCEL_*           -> stop the matching download/listing
//
// The callbacks run on platform threads and must return quickly; the work is done on a worker
// pool and answered later with CfExecute. The platform times a request out if the provider
// makes no progress for 60 seconds, and every CfExecute(TRANSFER_DATA) resets that timer.
//
// The process must stay running while the folder is used: with no connected provider, opening
// a placeholder fails with ERROR_CLOUD_FILE_PROVIDER_NOT_RUNNING (0x8007016A).

#include <memory>
#include <string>

#include "common/result.h"
#include "storage/storage_provider.h"

namespace bf::cfapi {

class CloudProvider {
public:
    CloudProvider(std::wstring syncRootPath, std::shared_ptr<storage::IStorageProvider> storage,
                  size_t workerThreads = 4);
    ~CloudProvider();  // disconnects
    CloudProvider(const CloudProvider&) = delete;
    CloudProvider& operator=(const CloudProvider&) = delete;

    Status Connect();
    void Disconnect();

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

}  // namespace bf::cfapi
