#pragma once

// Executes queued operations against the bucket and the local placeholders:
//
//   Upload   conflict check (HEAD vs. the base version), PutObject or multipart, then mark the
//            local file in sync with the new ETag. On a conflict nothing on the server is
//            overwritten: the local version is kept as "name (conflict YYYY-MM-DD).ext" and the
//            original name goes back to the server's version.
//   Folder   "prefix/" marker object + convert the local folder to a placeholder
//   Delete   move to the bucket trash (or delete)
//   Move     server-side copy, update identities of local placeholders, delete the old objects
//   Refresh  bring a placeholder up to the server's current version (after a failed download)
//
// Every function is idempotent: the queue may run an operation again after a crash.

#include <functional>
#include <memory>
#include <string>

#include "common/result.h"
#include "storage/storage_provider.h"
#include "sync/state_db.h"

namespace bf::cfapi {

struct EngineOptions {
    int trashRetentionDays = 30;
    uint64_t multipartThreshold = 8ull << 20;  // larger files use multipart upload
    uint64_t partSize = 8ull << 20;
};

class SyncEngine {
public:
    SyncEngine(std::wstring root, std::shared_ptr<storage::IStorageProvider> storage, sync::StateDb& db,
               EngineOptions options, std::function<void(const sync::Op&)> enqueue);

    Status Execute(const sync::Op& op);

    // Path of a key (or "prefix/") under the sync root.
    std::wstring LocalPath(const std::string& key) const;

private:
    Status Upload(const std::string& key);
    Status Folder(const std::string& prefix);
    Status Delete(const std::string& key, bool isDirectory);
    Status Move(const sync::Op& op);
    Status Refresh(const std::string& key);
    Status EnsureParentFolder(const std::string& key);
    Status ResolveConflict(void* handle, const std::wstring& path, const std::string& key,
                           const storage::ObjectInfo& remote, bool isPlaceholder);

    std::wstring root_;
    std::shared_ptr<storage::IStorageProvider> storage_;
    sync::StateDb& db_;
    EngineOptions options_;
    std::function<void(const sync::Op&)> enqueue_;
};

}  // namespace bf::cfapi
