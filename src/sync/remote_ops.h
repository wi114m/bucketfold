#pragma once

// Multi-request operations built from IStorageProvider primitives. S3 has no rename and no
// directories, so "move a file" is copy + delete and "move a folder" is that for every key
// under the prefix.

#include <map>
#include <string>
#include <string_view>
#include <vector>

#include "common/datetime.h"
#include "storage/storage_provider.h"

namespace bf::sync {

// Every key under prefix (recursive), including a "prefix/" folder marker if present.
Result<std::vector<std::string>> ListAllKeys(storage::IStorageProvider& storage, const std::string& prefix);

struct PrefixCopy {
    std::vector<std::string> sourceKeys;           // to delete once the move is committed
    std::map<std::string, std::string> newEtags;   // destination key -> ETag
};

// Copies every key under fromPrefix to the same relative key under toPrefix. Stops at the first
// failure (already-made copies stay; the caller decides). Both prefixes must end with '/'.
Result<PrefixCopy> CopyPrefix(storage::IStorageProvider& storage, const std::string& fromPrefix,
                              const std::string& toPrefix);

// Deletes all keys, continuing past failures; returns the first error.
Status DeleteKeys(storage::IStorageProvider& storage, const std::vector<std::string>& keys);

// ListAllKeys + DeleteKeys.
Status DeletePrefix(storage::IStorageProvider& storage, const std::string& prefix);

// --- Trash -------------------------------------------------------------------------------
// Deleted objects are moved to ".bucketfold-trash/<UTC time of the delete>/<original key>"
// instead of being destroyed, and purged after a retention period. The timestamp folder keeps
// repeated deletes of the same name apart and tells the purge how old an entry is.

inline constexpr std::string_view kTrashPrefix = ".bucketfold-trash/";

// "2026-12-01T114933Z/"
std::string TrashBatchFolder(TimePoint now);

// Moves one object (folder = false) or every object under a "prefix/" (folder = true) into the
// trash. Returns the trash location ("<kTrashPrefix><batch>/<key>"). A folder with no objects
// at all is not an error.
Result<std::string> MoveToTrash(storage::IStorageProvider& storage, const std::string& keyOrPrefix, bool folder,
                                TimePoint now);

struct PurgeResult {
    size_t deleted = 0;
    size_t kept = 0;
};

// Permanently deletes trash entries whose batch folder is older than retentionDays.
// Entries with an unparseable batch name are kept.
Result<PurgeResult> PurgeTrash(storage::IStorageProvider& storage, TimePoint now, int retentionDays);

}  // namespace bf::sync
