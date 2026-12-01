#pragma once

// Uploads local changes. Cloud Files has callbacks only for existing placeholders, so new files
// (which are plain files until we convert them) and edits are found by watching the folder:
//
//   ReadDirectoryChangesW (recursive) + a scan at startup
//     -> debounce per path (an editor saving a file produces several events)
//     -> skip placeholders that are still in sync (our own placeholder creation and hydration
//        also produce events; writing to a file clears its in-sync flag, so edits are not in sync)
//     -> PutObject, then CfConvertToPlaceholder / CfUpdatePlaceholder with MARK_IN_SYNC and the
//        new ETag in the identity.
//
// Deletes and renames of placeholders arrive as NOTIFY_DELETE / NOTIFY_RENAME callbacks and are
// handled by CloudProvider, not here.

#include <memory>
#include <string>

#include "common/result.h"
#include "storage/storage_provider.h"

namespace bf::cfapi {

class LocalChangeTracker {
public:
    // syncRoot: normalized path of the connected sync root.
    LocalChangeTracker(std::wstring syncRoot, std::shared_ptr<storage::IStorageProvider> storage);
    ~LocalChangeTracker();
    LocalChangeTracker(const LocalChangeTracker&) = delete;
    LocalChangeTracker& operator=(const LocalChangeTracker&) = delete;

    Status Start();  // watcher thread + initial scan
    void Stop();

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

}  // namespace bf::cfapi
