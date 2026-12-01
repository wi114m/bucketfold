#pragma once

// Multi-request operations built from IStorageProvider primitives. S3 has no rename and no
// directories, so "move a file" is copy + delete and "move a folder" is that for every key
// under the prefix.

#include <map>
#include <string>
#include <vector>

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

}  // namespace bf::sync
