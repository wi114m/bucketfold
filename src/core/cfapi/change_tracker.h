#pragma once

// Finds local changes and queues uploads. Cloud Files has callbacks only for existing
// placeholders, so new files (plain files until we convert them) and edits are found by watching
// the folder:
//
//   ReadDirectoryChangesW (recursive) + a scan at startup
//     -> debounce per path (an editor saving a file produces several events)
//     -> skip placeholders that are still in sync (our own placeholder creation and hydration
//        also produce events; writing to a file clears its in-sync flag, so edits are not in sync)
//     -> queue Upload (files) / Folder (new folders); SyncEngine does the rest.
//
// Deletes and renames of placeholders arrive as NOTIFY_DELETE / NOTIFY_RENAME callbacks and are
// queued by CloudProvider, not here.

#include <functional>
#include <memory>
#include <string>

#include "common/result.h"
#include "sync/state_db.h"

namespace bf::cfapi {

class LocalChangeTracker {
public:
    // syncRoot: normalized path of the connected sync root. populate fills a never-listed folder
    // (needed for pinned folders: our own enumerations do not trigger FETCH_PLACEHOLDERS).
    LocalChangeTracker(std::wstring syncRoot, std::function<void(const sync::Op&)> enqueue,
                       std::function<Status(const std::wstring& relativeDir)> populate);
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
