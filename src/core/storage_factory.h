#pragma once

#include <memory>

#include "common/result.h"
#include "config/config.h"
#include "config/credentials.h"
#include "storage/storage_provider.h"

namespace bf {

// Storage backend for a profile: S3 over a process-wide WinHTTP session, or the in-memory demo
// store for demo:// profiles (keys ignored). Used by the CLI and the tray app alike.
Result<std::shared_ptr<storage::IStorageProvider>> CreateStorage(const config::Profile& profile,
                                                                 const config::S3Keys& keys);

// Loads the profile's keys from Credential Manager (unless demo) and calls CreateStorage.
Result<std::shared_ptr<storage::IStorageProvider>> CreateStorageWithStoredKeys(const config::Profile& profile);

// Lists one key to prove the endpoint, bucket and keys work.
Status TestConnection(const config::Profile& profile, const config::S3Keys& keys);

}  // namespace bf
