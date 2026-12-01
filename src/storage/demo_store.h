#pragma once

#include <memory>

#include "storage/memory_provider.h"

namespace bf::storage {

// Sample "bucket" for demo:// profiles and `bucketfold mount --demo`: nested folders, 1,500 files
// in one folder, Unicode and invalid names, a 32 MB file served at 8 MB/s, trash entries.
// With writeDump, the contents are written to %TEMP%\bucketfold-demo-store.txt after each change.
std::shared_ptr<MemoryStorageProvider> MakeDemoStorage(bool writeDump);

}  // namespace bf::storage
