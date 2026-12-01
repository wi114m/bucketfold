#include "core/cfapi/cfapi_include.h"

#include "core/cfapi/cloud_provider.h"

#include <algorithm>
#include <atomic>
#include <map>
#include <mutex>
#include <set>

#include "common/log.h"
#include "common/strings.h"
#include "common/thread_pool.h"
#include "core/cfapi/cf_util.h"
#include "core/cfapi/change_tracker.h"
#include "core/cfapi/names.h"
#include "core/cfapi/placeholder_identity.h"
#include "core/cfapi/sync_engine.h"
#include "sync/network_monitor.h"
#include "sync/op_queue.h"
#include "sync/remote_ops.h"
#include "sync/state_db.h"

namespace bf::cfapi {
namespace {

using storage::IStorageProvider;

// CF_OPERATION_PARAMETERS::ParamSize must cover the header plus the union member in use. The SDK
// does not provide a macro for this (Microsoft's CloudMirror sample defines one like this).
#define BF_CF_SIZE_OF_OP_PARAM(field) \
    (FIELD_OFFSET(CF_OPERATION_PARAMETERS, field) + RTL_FIELD_SIZE(CF_OPERATION_PARAMETERS, field))

// TRANSFER_DATA offsets and lengths must be multiples of 4 KiB, except a final chunk that ends
// exactly at end of file. Violations fail with ERROR_CLOUD_FILE_INVALID_REQUEST.
constexpr int64_t kAlign = 4096;
constexpr size_t kTransferChunk = 1 << 20;  // 1 MiB: a multiple of kAlign

int64_t AlignDown(int64_t v) { return v / kAlign * kAlign; }
int64_t AlignUp(int64_t v) { return (v + kAlign - 1) / kAlign * kAlign; }

// How a storage error is reported to the application that opened the file.
NTSTATUS ToNtStatus(const Error& e) {
    switch (e.kind) {
        case ErrorKind::Network: return STATUS_CLOUD_FILE_NETWORK_UNAVAILABLE;
        case ErrorKind::Auth: return STATUS_CLOUD_FILE_AUTHENTICATION_FAILED;
        case ErrorKind::PreconditionFailed: return STATUS_CLOUD_FILE_NOT_IN_SYNC;
        case ErrorKind::Cancelled: return STATUS_CLOUD_FILE_REQUEST_CANCELED;
        default: return STATUS_CLOUD_FILE_UNSUCCESSFUL;
    }
}

// Everything a worker needs, copied out of the callback: CF_CALLBACK_INFO is only valid during
// the callback.
struct Request {
    CF_CONNECTION_KEY connectionKey{};
    CF_TRANSFER_KEY transferKey{};
    CF_REQUEST_KEY requestKey{};
    std::vector<uint8_t> identity;
    std::wstring path;
    int64_t fileSize = 0;
    std::string process;
    std::shared_ptr<std::atomic<bool>> cancelled = std::make_shared<std::atomic<bool>>(false);
};

Request CopyRequest(const CF_CALLBACK_INFO* info) {
    Request r;
    r.connectionKey = info->ConnectionKey;
    r.transferKey = info->TransferKey;
    r.requestKey = info->RequestKey;
    if (info->FileIdentity && info->FileIdentityLength) {
        const auto* p = static_cast<const uint8_t*>(info->FileIdentity);
        r.identity.assign(p, p + info->FileIdentityLength);
    }
    if (info->VolumeDosName) r.path = info->VolumeDosName;
    if (info->NormalizedPath) r.path += info->NormalizedPath;
    r.fileSize = info->FileSize.QuadPart;
    if (info->ProcessInfo && info->ProcessInfo->ImagePath) {
        std::wstring_view image = info->ProcessInfo->ImagePath;
        if (const size_t slash = image.find_last_of(L'\\'); slash != std::wstring_view::npos) {
            image.remove_prefix(slash + 1);
        }
        r.process = WideToUtf8(image) + " (pid " + std::to_string(info->ProcessInfo->ProcessId) + ")";
    }
    return r;
}

CF_OPERATION_INFO OperationInfo(const Request& r, CF_OPERATION_TYPE type) {
    CF_OPERATION_INFO op{};
    op.StructSize = sizeof op;
    op.Type = type;
    op.ConnectionKey = r.connectionKey;
    op.TransferKey = r.transferKey;
    op.RequestKey = r.requestKey;
    return op;
}

HRESULT TransferData(const Request& r, const void* data, int64_t offset, int64_t length, NTSTATUS status) {
    const auto op = OperationInfo(r, CF_OPERATION_TYPE_TRANSFER_DATA);
    CF_OPERATION_PARAMETERS p{};
    p.ParamSize = BF_CF_SIZE_OF_OP_PARAM(TransferData);
    p.TransferData.Flags = CF_OPERATION_TRANSFER_DATA_FLAG_NONE;
    p.TransferData.CompletionStatus = status;
    p.TransferData.Buffer = data;
    p.TransferData.Offset = Li(offset);
    p.TransferData.Length = Li(length);
    return CfExecute(&op, &p);
}

HRESULT TransferPlaceholders(const Request& r, CF_PLACEHOLDER_CREATE_INFO* entries, DWORD count, NTSTATUS status) {
    const auto op = OperationInfo(r, CF_OPERATION_TYPE_TRANSFER_PLACEHOLDERS);
    CF_OPERATION_PARAMETERS p{};
    p.ParamSize = BF_CF_SIZE_OF_OP_PARAM(TransferPlaceholders);
    // DISABLE_ON_DEMAND_POPULATION: this directory is now complete; later enumerations are
    // served from disk without calling us. Only set on success, so a failed listing (offline)
    // is retried the next time the folder is opened.
    p.TransferPlaceholders.Flags = status == STATUS_SUCCESS
                                       ? CF_OPERATION_TRANSFER_PLACEHOLDERS_FLAG_DISABLE_ON_DEMAND_POPULATION
                                       : CF_OPERATION_TRANSFER_PLACEHOLDERS_FLAG_NONE;
    p.TransferPlaceholders.CompletionStatus = status;
    p.TransferPlaceholders.PlaceholderTotalCount = Li(count);
    p.TransferPlaceholders.PlaceholderArray = count ? entries : nullptr;
    p.TransferPlaceholders.PlaceholderCount = count;
    return CfExecute(&op, &p);
}

// NOTIFY_DELETE / NOTIFY_RENAME are questions: the platform holds the local operation until we
// answer. Every such callback must be answered (with the matching ACK type), otherwise the
// operation hangs until the 60-second timeout.
HRESULT AckDelete(const Request& r, NTSTATUS status) {
    const auto op = OperationInfo(r, CF_OPERATION_TYPE_ACK_DELETE);
    CF_OPERATION_PARAMETERS p{};
    p.ParamSize = BF_CF_SIZE_OF_OP_PARAM(AckDelete);
    p.AckDelete.Flags = CF_OPERATION_ACK_DELETE_FLAG_NONE;
    p.AckDelete.CompletionStatus = status;
    return CfExecute(&op, &p);
}

HRESULT AckRename(const Request& r, NTSTATUS status) {
    const auto op = OperationInfo(r, CF_OPERATION_TYPE_ACK_RENAME);
    CF_OPERATION_PARAMETERS p{};
    p.ParamSize = BF_CF_SIZE_OF_OP_PARAM(AckRename);
    p.AckRename.Flags = CF_OPERATION_ACK_RENAME_FLAG_NONE;
    p.AckRename.CompletionStatus = status;
    return CfExecute(&op, &p);
}

std::wstring Lower(std::wstring s) {
    CharLowerBuffW(s.data(), static_cast<DWORD>(s.size()));
    return s;
}

// The sync root path as the platform reports paths in callbacks (final, normalized, no \\?\).
std::wstring NormalizePath(const std::wstring& path) {
    HANDLE h = CreateFileW(path.c_str(), FILE_READ_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                           nullptr, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, nullptr);
    if (h == INVALID_HANDLE_VALUE) return path;
    std::wstring out(MAX_PATH, L'\0');
    DWORD n = GetFinalPathNameByHandleW(h, out.data(), static_cast<DWORD>(out.size()), FILE_NAME_NORMALIZED);
    if (n >= out.size()) {
        out.resize(n + 1);
        n = GetFinalPathNameByHandleW(h, out.data(), static_cast<DWORD>(out.size()), FILE_NAME_NORMALIZED);
    }
    CloseHandle(h);
    if (n == 0) return path;
    out.resize(n);
    if (out.starts_with(L"\\\\?\\UNC\\")) return L"\\\\" + out.substr(8);
    if (out.starts_with(L"\\\\?\\")) return out.substr(4);
    return out;
}

}  // namespace

struct CloudProvider::Impl {
    std::wstring root;  // normalized in Connect()
    std::shared_ptr<IStorageProvider> storage;
    ProviderOptions options;
    ThreadPool pool;  // hydration and population: must stay responsive

    std::unique_ptr<sync::StateDb> db;
    std::unique_ptr<SyncEngine> engine;
    std::unique_ptr<sync::OperationQueue> queue;
    std::unique_ptr<sync::NetworkMonitor> network;
    std::unique_ptr<LocalChangeTracker> tracker;

    CF_CONNECTION_KEY connectionKey{};
    bool connected = false;
    CF_SYNC_PROVIDER_STATUS publishedStatus = CF_PROVIDER_STATUS_DISCONNECTED;

    std::mutex activeMutex;
    std::map<LONGLONG, std::shared_ptr<std::atomic<bool>>> active;  // TransferKey -> cancel flag

    // Renames confirmed in NOTIFY_RENAME, waiting for RENAME_COMPLETION (keyed by the lowercase
    // new full path). The move is queued only once the local rename really happened.
    struct PendingRename {
        bool isDirectory;
        bool wasInSync;  // a rename clears the item's in-sync flag; restore it if nothing was pending
        std::string oldKey, newKey;
    };
    std::mutex renameMutex;
    std::map<std::wstring, PendingRename> pendingRenames;

    Impl(std::wstring r, std::shared_ptr<IStorageProvider> s, ProviderOptions o)
        : root(std::move(r)), storage(std::move(s)), options(std::move(o)), pool(options.workerThreads) {}

    void Enqueue(const sync::Op& op) {
        if (queue) queue->Enqueue(op);
    }

    // Full path -> path relative to the sync root ("" for the root), nullopt if outside it.
    std::optional<std::wstring> Relative(const std::wstring& full) const {
        if (full.size() == root.size() && CompareStringOrdinal(full.c_str(), -1, root.c_str(), -1, TRUE) == CSTR_EQUAL) {
            return std::wstring{};
        }
        if (full.size() > root.size() + 1 && full[root.size()] == L'\\' &&
            CompareStringOrdinal(full.c_str(), static_cast<int>(root.size()), root.c_str(),
                                 static_cast<int>(root.size()), TRUE) == CSTR_EQUAL) {
            return full.substr(root.size() + 1);
        }
        return std::nullopt;
    }

    void Track(const Request& r) {
        std::lock_guard lock(activeMutex);
        active[r.transferKey.QuadPart] = r.cancelled;
    }
    void Untrack(const Request& r) {
        std::lock_guard lock(activeMutex);
        active.erase(r.transferKey.QuadPart);
    }
    void Cancel(const CF_CALLBACK_INFO* info) {
        std::lock_guard lock(activeMutex);
        if (auto it = active.find(info->TransferKey.QuadPart); it != active.end()) it->second->store(true);
    }

    void FetchData(const Request& r, int64_t offset, int64_t length);
    void FetchPlaceholders(const Request& r);

    // One folder level, listed and turned into CF_PLACEHOLDER_CREATE_INFO (which point into
    // `entries`, so the listing stays on the heap and is never copied).
    struct FolderListing {
        struct Entry {
            std::wstring name;
            std::vector<uint8_t> identity;
            bool isDirectory;
            LARGE_INTEGER time;
            const storage::ObjectInfo* object;  // files only, points into `files`
        };
        std::string prefix;
        std::vector<storage::ObjectInfo> files;
        std::vector<std::string> dirs;
        std::vector<Entry> entries;
        std::vector<CF_PLACEHOLDER_CREATE_INFO> infos;
        size_t skipped = 0;
    };
    Result<std::unique_ptr<FolderListing>> ListFolder(const std::string& prefix, const std::atomic<bool>* cancelled);
    void RecordPopulated(const FolderListing& listing);
    Status PopulateNow(const std::wstring& relativeDir);

    // --- static callbacks (platform threads) ---

    static void CALLBACK OnFetchData(const CF_CALLBACK_INFO* info, const CF_CALLBACK_PARAMETERS* params) {
        auto* self = static_cast<Impl*>(info->CallbackContext);
        Request r = CopyRequest(info);
        const int64_t offset = params->FetchData.RequiredFileOffset.QuadPart;
        const int64_t length = params->FetchData.RequiredLength.QuadPart;
        self->Track(r);
        if (!self->pool.Post([self, r, offset, length] {
                self->FetchData(r, offset, length);
                self->Untrack(r);
            })) {
            TransferData(r, nullptr, offset, length, STATUS_CLOUD_FILE_PROVIDER_TERMINATED);
            self->Untrack(r);
        }
    }

    static void CALLBACK OnCancelFetchData(const CF_CALLBACK_INFO* info, const CF_CALLBACK_PARAMETERS*) {
        static_cast<Impl*>(info->CallbackContext)->Cancel(info);
    }

    static void CALLBACK OnFetchPlaceholders(const CF_CALLBACK_INFO* info, const CF_CALLBACK_PARAMETERS*) {
        auto* self = static_cast<Impl*>(info->CallbackContext);
        Request r = CopyRequest(info);
        self->Track(r);
        if (!self->pool.Post([self, r] {
                self->FetchPlaceholders(r);
                self->Untrack(r);
            })) {
            TransferPlaceholders(r, nullptr, 0, STATUS_CLOUD_FILE_PROVIDER_TERMINATED);
            self->Untrack(r);
        }
    }

    static void CALLBACK OnCancelFetchPlaceholders(const CF_CALLBACK_INFO* info, const CF_CALLBACK_PARAMETERS*) {
        static_cast<Impl*>(info->CallbackContext)->Cancel(info);
    }

    // Deletes and renames are allowed immediately and the remote side is queued: this is what
    // makes them work offline, and large folder renames no longer race the 60-second timeout.
    static void CALLBACK OnNotifyDelete(const CF_CALLBACK_INFO* info, const CF_CALLBACK_PARAMETERS* params) {
        auto* self = static_cast<Impl*>(info->CallbackContext);
        const Request r = CopyRequest(info);
        const bool isDir = params->Delete.Flags & CF_CALLBACK_DELETE_FLAG_IS_DIRECTORY;
        if (const auto relative = self->Relative(r.path); relative && !relative->empty()) {
            self->Enqueue({0, sync::OpType::Delete, RelativePathToKey(*relative) + (isDir ? "/" : ""), {}, isDir});
        }
        AckDelete(r, STATUS_SUCCESS);
    }

    static void CALLBACK OnNotifyRename(const CF_CALLBACK_INFO* info, const CF_CALLBACK_PARAMETERS* params) {
        auto* self = static_cast<Impl*>(info->CallbackContext);
        const Request r = CopyRequest(info);
        const auto flags = params->Rename.Flags;
        const bool isDir = flags & CF_CALLBACK_RENAME_FLAG_IS_DIRECTORY;
        // TargetPath is volume-relative like NormalizedPath ("\Users\...").
        std::wstring target = params->Rename.TargetPath ? params->Rename.TargetPath : L"";
        if (!target.empty() && target.front() == L'\\' && info->VolumeDosName) target = info->VolumeDosName + target;

        const auto from = (flags & CF_CALLBACK_RENAME_FLAG_SOURCE_IN_SCOPE) ? self->Relative(r.path) : std::nullopt;
        const auto to = (flags & CF_CALLBACK_RENAME_FLAG_TARGET_IN_SCOPE) ? self->Relative(target) : std::nullopt;
        const std::string suffix = isDir ? "/" : "";
        if (from && !from->empty() && !to) {
            // Moved out of the folder (including to the Recycle Bin): gone from the bucket's view.
            self->Enqueue({0, sync::OpType::Delete, RelativePathToKey(*from) + suffix, {}, isDir});
        } else if (from && !from->empty() && to && !to->empty()) {
            PendingRename pending{isDir, false, RelativePathToKey(*from) + suffix, RelativePathToKey(*to) + suffix};
            if (const auto st = GetPathState(r.path)) pending.wasInSync = st->IsPlaceholder() && st->IsInSync();
            std::lock_guard lock(self->renameMutex);
            self->pendingRenames[Lower(target)] = std::move(pending);
        }
        AckRename(r, STATUS_SUCCESS);
    }

    static void CALLBACK OnNotifyRenameCompletion(const CF_CALLBACK_INFO* info, const CF_CALLBACK_PARAMETERS*) {
        auto* self = static_cast<Impl*>(info->CallbackContext);
        std::wstring newPath = info->VolumeDosName ? info->VolumeDosName : L"";
        if (info->NormalizedPath) newPath += info->NormalizedPath;
        PendingRename pending;
        {
            std::lock_guard lock(self->renameMutex);
            auto it = self->pendingRenames.find(Lower(newPath));
            if (it == self->pendingRenames.end()) return;
            pending = std::move(it->second);
            self->pendingRenames.erase(it);
        }
        if (pending.wasInSync) {
            // Without this the watcher would see a not-in-sync file and upload it again in full.
            HANDLE h = CreateFileW(newPath.c_str(), FILE_WRITE_ATTRIBUTES,
                                   FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
                                   FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
            if (h != INVALID_HANDLE_VALUE) {
                CfSetInSyncState(h, CF_IN_SYNC_STATE_IN_SYNC, CF_SET_IN_SYNC_FLAG_NONE, nullptr);
                CloseHandle(h);
            }
        }
        self->Enqueue({0, sync::OpType::Move, pending.oldKey, pending.newKey, pending.isDirectory});
    }
};

void CloudProvider::Impl::FetchData(const Request& r, int64_t requiredOffset, int64_t requiredLength) {
    const auto id = DecodeIdentity(r.identity.data(), r.identity.size());
    if (!id || id->isDirectory) {
        LogError("hydration: placeholder has no valid identity: " + WideToUtf8(r.path));
        TransferData(r, nullptr, requiredOffset, requiredLength, STATUS_CLOUD_FILE_METADATA_CORRUPT);
        return;
    }

    // Download the required range, widened to 4 KiB boundaries (clamped to the file size).
    const int64_t start = AlignDown(requiredOffset);
    const int64_t end = std::min(r.fileSize, AlignUp(requiredOffset + requiredLength));
    LogInfo("hydrate " + id->key + " [" + std::to_string(start) + ", " + std::to_string(end) + ") for " +
            (r.process.empty() ? "unknown process" : r.process));

    std::string buffer;
    buffer.reserve(kTransferChunk + 256 * 1024);
    int64_t next = start;  // next offset to hand to the platform
    HRESULT transferError = S_OK;

    auto flush = [&](bool final) {
        // Until the end, only whole 4 KiB blocks may be transferred; the tail waits in the buffer.
        const size_t n = final ? buffer.size() : buffer.size() / kAlign * kAlign;
        if (n == 0) return true;
        const HRESULT hr = TransferData(r, buffer.data(), next, static_cast<int64_t>(n), STATUS_SUCCESS);
        if (FAILED(hr)) {
            transferError = hr;
            return false;
        }
        next += static_cast<int64_t>(n);
        buffer.erase(0, n);
        CfReportProviderProgress(r.connectionKey, r.transferKey, Li(end - start), Li(next - start));
        return true;
    };

    storage::RangeRequest request{id->key, static_cast<uint64_t>(start), static_cast<uint64_t>(end - start), id->etag};
    auto result = storage->GetRange(request, [&](std::string_view chunk) {
        if (r.cancelled->load()) return false;
        buffer.append(chunk);
        return buffer.size() < kTransferChunk || flush(false);
    });

    if (result && flush(true) && next == end) {
        LogInfo("hydrated " + id->key + " (" + std::to_string(end - start) + " bytes)");
        return;
    }
    if (r.cancelled->load()) {
        LogInfo("hydration cancelled: " + id->key);  // the platform already gave up on this request
        return;
    }
    if (FAILED(transferError)) {
        // Typically the app closed the file or the request timed out; nothing left to answer.
        LogWarn("hydration of " + id->key + ": CfExecute(TRANSFER_DATA) failed " + Hex(transferError));
        return;
    }

    NTSTATUS status = STATUS_CLOUD_FILE_UNSUCCESSFUL;
    if (!result) {
        status = ToNtStatus(result.error());
        const ErrorKind kind = result.error().kind;
        if (kind == ErrorKind::PreconditionFailed || kind == ErrorKind::NotFound) {
            // The object changed or vanished on the server since the placeholder was made: bring
            // the placeholder up to date, so the next open gets the current version.
            LogWarn("hydration of " + id->key + ": " +
                    (kind == ErrorKind::NotFound ? "deleted" : "changed") + " on the server; refreshing");
            Enqueue({0, sync::OpType::Refresh, id->key});
        } else {
            LogError("hydration of " + id->key + " failed: " + result.error().ToString());
        }
    } else {
        LogError("hydration of " + id->key + ": incomplete transfer");
    }
    // Fail what is still outstanding of the required range.
    const int64_t failFrom = std::max(next, start);
    TransferData(r, nullptr, failFrom, std::max<int64_t>(end - failFrom, 1), status);
}

Result<std::unique_ptr<CloudProvider::Impl::FolderListing>> CloudProvider::Impl::ListFolder(
    const std::string& prefix, const std::atomic<bool>* cancelled) {
    auto listing = std::make_unique<FolderListing>();
    listing->prefix = prefix;
    storage::ListRequest list{prefix, "/", {}, 1000};
    do {
        if (cancelled && cancelled->load()) return Error{ErrorKind::Cancelled, "listing cancelled"};
        auto page = storage->List(list);
        if (!page) {
            LogError("listing '" + prefix + "' failed: " + page.error().ToString());
            return std::move(page).error();
        }
        listing->files.insert(listing->files.end(), page->objects.begin(), page->objects.end());
        listing->dirs.insert(listing->dirs.end(), page->commonPrefixes.begin(), page->commonPrefixes.end());
        list.continuationToken = page->isTruncated ? page->nextContinuationToken : std::string{};
    } while (!list.continuationToken.empty());

    // Build all entries first: CF_PLACEHOLDER_CREATE_INFO points into names/identities, so those
    // must not move until the placeholders are created (the listing lives on the heap for that).
    auto& entries = listing->entries;
    entries.reserve(listing->dirs.size() + listing->files.size());
    std::set<std::wstring> seen;  // NTFS names are case-insensitive: "A.txt" and "a.txt" collide

    auto add = [&](std::string_view segment, const std::string& key, bool isDir, const storage::ObjectInfo* object) {
        auto name = KeySegmentToFileName(segment);
        if (!name) {
            LogWarn("skipping '" + key + "': not a valid Windows file name");
            ++listing->skipped;
            return;
        }
        std::wstring upper = *name;
        CharUpperBuffW(upper.data(), static_cast<DWORD>(upper.size()));
        if (!seen.insert(upper).second) {
            LogWarn("skipping '" + key + "': differs from another entry only by letter case");
            ++listing->skipped;
            return;
        }
        auto identity = EncodeIdentity({isDir, key, object ? object->etag : std::string{}});
        if (identity.empty()) {
            LogWarn("skipping '" + key + "': key too long for a placeholder identity");
            ++listing->skipped;
            return;
        }
        entries.push_back({std::move(*name), std::move(identity), isDir,
                           ToFileTime(object ? object->lastModified : TimePoint{}), object});
    };

    for (const auto& d : listing->dirs) {  // "photos/2024/" -> "2024"
        if (prefix.empty() && d == sync::kTrashPrefix) continue;  // the bucket trash is not shown
        std::string_view segment = std::string_view(d).substr(prefix.size());
        if (!segment.empty() && segment.back() == '/') segment.remove_suffix(1);
        add(segment, d, true, nullptr);
    }
    for (const auto& f : listing->files) {
        if (f.key.size() <= prefix.size() || f.key.back() == '/') continue;  // "folder/" marker objects
        add(std::string_view(f.key).substr(prefix.size()), f.key, false, &f);
    }

    listing->infos.resize(entries.size());
    for (size_t i = 0; i < entries.size(); ++i) {
        const auto& e = entries[i];
        CF_PLACEHOLDER_CREATE_INFO& c = listing->infos[i];
        c.RelativeFileName = e.name.c_str();
        c.FsMetadata.BasicInfo.CreationTime = e.time;
        c.FsMetadata.BasicInfo.LastWriteTime = e.time;
        c.FsMetadata.BasicInfo.LastAccessTime = e.time;
        c.FsMetadata.BasicInfo.ChangeTime = e.time;
        c.FsMetadata.BasicInfo.FileAttributes = e.isDirectory ? FILE_ATTRIBUTE_DIRECTORY : FILE_ATTRIBUTE_NORMAL;
        c.FsMetadata.FileSize = Li(e.object ? static_cast<int64_t>(e.object->size) : 0);
        c.FileIdentity = e.identity.data();
        c.FileIdentityLength = static_cast<DWORD>(e.identity.size());
        // MARK_IN_SYNC: the placeholder matches the server. Directories are created WITHOUT
        // DISABLE_ON_DEMAND_POPULATION, so opening one triggers FETCH_PLACEHOLDERS for it.
        c.Flags = CF_PLACEHOLDER_CREATE_FLAG_MARK_IN_SYNC;
    }
    return listing;
}

void CloudProvider::Impl::RecordPopulated(const FolderListing& listing) {
    size_t failed = 0, createdDirs = 0;
    std::vector<sync::ItemState> created;  // base versions for later conflict checks
    for (size_t i = 0; i < listing.infos.size(); ++i) {
        const auto& e = listing.entries[i];
        const HRESULT result = listing.infos[i].Result;
        if (e.isDirectory) ++createdDirs;
        if (SUCCEEDED(result)) {
            if (const auto* o = e.object) created.push_back({o->key, o->etag, o->size, o->lastModified, sync::ItemStatus::InSync});
        } else if (result != HRESULT_FROM_WIN32(ERROR_FILE_EXISTS) && result != HRESULT_FROM_WIN32(ERROR_ALREADY_EXISTS)) {
            LogWarn("placeholder '" + WideToUtf8(e.name) + "' failed: " + Hex(result));
            ++failed;
        }
    }
    if (db && !created.empty()) LogIfFailed(db->UpsertItems(created), "sync state");
    const std::string& prefix = listing.prefix;
    LogInfo("populated '" + (prefix.empty() ? std::string("/") : prefix) + "': " + std::to_string(createdDirs) +
            " folder(s), " + std::to_string(listing.entries.size() - createdDirs) + " file(s)" +
            (listing.skipped ? ", " + std::to_string(listing.skipped) + " skipped" : "") +
            (failed ? ", " + std::to_string(failed) + " failed" : ""));
}

void CloudProvider::Impl::FetchPlaceholders(const Request& r) {
    // Directories we created carry their prefix in the identity; the sync root itself has none.
    std::string prefix;
    if (!r.identity.empty()) {
        const auto id = DecodeIdentity(r.identity.data(), r.identity.size());
        if (!id || !id->isDirectory) {
            LogError("populate: directory has no valid identity: " + WideToUtf8(r.path));
            TransferPlaceholders(r, nullptr, 0, STATUS_CLOUD_FILE_METADATA_CORRUPT);
            return;
        }
        prefix = id->key;
    }
    auto listing = ListFolder(prefix, r.cancelled.get());
    if (!listing) {
        if (listing.error().kind != ErrorKind::Cancelled) TransferPlaceholders(r, nullptr, 0, ToNtStatus(listing.error()));
        return;
    }
    if (r.cancelled->load()) return;
    auto& infos = (*listing)->infos;
    const HRESULT hr = TransferPlaceholders(r, infos.data(), static_cast<DWORD>(infos.size()), STATUS_SUCCESS);
    if (FAILED(hr)) {
        LogError("populate '" + prefix + "': CfExecute(TRANSFER_PLACEHOLDERS) failed " + Hex(hr));
        return;
    }
    RecordPopulated(**listing);
}

Status CloudProvider::Impl::PopulateNow(const std::wstring& relativeDir) {
    // The platform does not send FETCH_PLACEHOLDERS for enumerations by the provider's own
    // process (observed: our FindFirstFile of a never-opened folder returned it empty), so when
    // we need a folder's contents ourselves (pinning) we create the placeholders directly and
    // then mark the folder as fully populated.
    const std::wstring dir = relativeDir.empty() ? root : root + L"\\" + relativeDir;
    HANDLE h = CreateFileW(dir.c_str(), FILE_READ_ATTRIBUTES | FILE_WRITE_ATTRIBUTES,
                           FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
                           FILE_FLAG_BACKUP_SEMANTICS, nullptr);
    if (h == INVALID_HANDLE_VALUE) return Error{ErrorKind::Internal, "cannot open " + WideToUtf8(dir)};
    const auto id = ReadIdentity(h);
    if (!id || !id->isDirectory) {
        CloseHandle(h);
        return Error{ErrorKind::Internal, "folder has no identity: " + WideToUtf8(dir)};
    }
    auto listing = ListFolder(id->key, nullptr);
    if (!listing) {
        CloseHandle(h);
        return std::move(listing).error();
    }
    auto& infos = (*listing)->infos;
    DWORD processed = 0;
    HRESULT hr = infos.empty() ? S_OK
                               : CfCreatePlaceholders(dir.c_str(), infos.data(), static_cast<DWORD>(infos.size()),
                                                      CF_CREATE_FLAG_NONE, &processed);
    if (SUCCEEDED(hr)) {
        const auto identity = EncodeIdentity(*id);  // passed again so it is certainly kept
        hr = CfUpdatePlaceholder(h, nullptr, identity.data(), static_cast<DWORD>(identity.size()), nullptr, 0,
                                 CF_UPDATE_FLAG_DISABLE_ON_DEMAND_POPULATION, nullptr, nullptr);
    }
    CloseHandle(h);
    RecordPopulated(**listing);
    if (FAILED(hr)) return Error{ErrorKind::Internal, "populating " + WideToUtf8(dir) + " failed " + Hex(hr)};
    return {};
}

CloudProvider::CloudProvider(std::wstring syncRootPath, std::shared_ptr<storage::IStorageProvider> storage,
                             ProviderOptions options)
    : impl_(std::make_unique<Impl>(std::move(syncRootPath), std::move(storage), std::move(options))) {}

CloudProvider::~CloudProvider() {
    Disconnect();
}

Status CloudProvider::Connect() {
    Impl& m = *impl_;
    if (m.connected) return {};
    if (m.options.stateDbPath.empty()) return Error{ErrorKind::InvalidArgument, "no state database path"};
    m.root = NormalizePath(m.root);

    auto db = sync::StateDb::Open(m.options.stateDbPath);
    if (!db) return std::move(db).error();
    m.db = std::move(*db);
    EngineOptions engineOptions;
    engineOptions.trashRetentionDays = m.options.trashRetentionDays;
    m.engine = std::make_unique<SyncEngine>(m.root, m.storage, *m.db, engineOptions,
                                            [&m](const sync::Op& op) { m.Enqueue(op); });
    m.queue = std::make_unique<sync::OperationQueue>(*m.db, [&m](const sync::Op& op) { return m.engine->Execute(op); });

    static const CF_CALLBACK_REGISTRATION kCallbacks[] = {
        {CF_CALLBACK_TYPE_FETCH_DATA, Impl::OnFetchData},
        {CF_CALLBACK_TYPE_CANCEL_FETCH_DATA, Impl::OnCancelFetchData},
        {CF_CALLBACK_TYPE_FETCH_PLACEHOLDERS, Impl::OnFetchPlaceholders},
        {CF_CALLBACK_TYPE_CANCEL_FETCH_PLACEHOLDERS, Impl::OnCancelFetchPlaceholders},
        {CF_CALLBACK_TYPE_NOTIFY_DELETE, Impl::OnNotifyDelete},
        {CF_CALLBACK_TYPE_NOTIFY_RENAME, Impl::OnNotifyRename},
        {CF_CALLBACK_TYPE_NOTIFY_RENAME_COMPLETION, Impl::OnNotifyRenameCompletion},
        CF_CALLBACK_REGISTRATION_END,
    };
    const HRESULT hr = CfConnectSyncRoot(m.root.c_str(), kCallbacks, &m,
                                         CF_CONNECT_FLAG_REQUIRE_PROCESS_INFO | CF_CONNECT_FLAG_REQUIRE_FULL_FILE_PATH,
                                         &m.connectionKey);
    if (FAILED(hr)) {
        Error e{ErrorKind::Internal, "CfConnectSyncRoot failed: " + Win32Message(static_cast<uint32_t>(hr)) + " " + Hex(hr)};
        if (hr == HRESULT_FROM_WIN32(ERROR_CLOUD_FILE_NOT_UNDER_SYNC_ROOT)) {
            e.message += " (the folder is not a registered sync root)";
        }
        return e;
    }
    m.connected = true;

    if (const size_t pending = m.db->PendingCount()) {
        LogInfo("resuming " + std::to_string(pending) + " queued operation(s) from the last session");
    }
    m.queue->Start();
    m.network = std::make_unique<sync::NetworkMonitor>([&m] {
        // Fires for every interface change (several per reconnect); resetting is cheap.
        LogIfFailed(m.db->ResetBackoff(), "sync state");
        m.queue->Wake();
    });

    if (m.options.trashRetentionDays > 0) {
        m.pool.Post([&m] {
            auto purged = sync::PurgeTrash(*m.storage, std::chrono::system_clock::now(), m.options.trashRetentionDays);
            if (!purged) {
                LogWarn("trash cleanup failed: " + purged.error().ToString());
            } else if (purged->deleted) {
                LogInfo("trash cleanup: removed " + std::to_string(purged->deleted) + " object(s) older than " +
                        std::to_string(m.options.trashRetentionDays) + " days");
            }
        });
    }
    m.tracker = std::make_unique<LocalChangeTracker>(
        m.root, [&m](const sync::Op& op) { m.Enqueue(op); },
        [&m](const std::wstring& relativeDir) { return m.PopulateNow(relativeDir); });
    return m.tracker->Start();
}

void CloudProvider::Disconnect() {
    Impl& m = *impl_;
    if (!m.connected) return;
    if (m.tracker) m.tracker->Stop();
    m.network.reset();
    // After this returns no new callbacks arrive; outstanding requests are failed by the
    // platform, so our workers' late CfExecute calls just return an error.
    CfDisconnectSyncRoot(m.connectionKey);
    m.connected = false;
    {
        std::lock_guard lock(m.activeMutex);
        for (auto& [key, flag] : m.active) flag->store(true);
    }
    m.pool.Shutdown();
    if (m.queue) m.queue->Stop();  // queued operations stay in the database for next time
}

void CloudProvider::RetryNow() {
    if (!impl_->db || !impl_->queue) return;
    LogIfFailed(impl_->db->ResetBackoff(), "sync state");
    impl_->queue->Wake();
}

ProviderStatus CloudProvider::GetStatus() {
    if (!impl_->db || !impl_->queue) return {};
    return {impl_->db->PendingCount(), impl_->db->Failed().size(), impl_->queue->IsPaused(), impl_->queue->IsOffline(),
            impl_->queue->LastError()};
}

void CloudProvider::SetPaused(bool paused) {
    if (impl_->queue) impl_->queue->SetPaused(paused);
}

void CloudProvider::PublishStatus() {
    Impl& m = *impl_;
    if (!m.connected) return;
    const ProviderStatus s = GetStatus();
    CF_SYNC_PROVIDER_STATUS status = CF_PROVIDER_STATUS_IDLE;
    if (s.offline) {
        status = CF_PROVIDER_STATUS_CONNECTIVITY_LOST;
    } else if (s.failedOperations > 0) {
        status = CF_PROVIDER_STATUS_ERROR;
    } else if (s.pendingOperations > 0 && !s.paused) {
        status = CF_PROVIDER_STATUS_SYNC_INCREMENTAL;
    }
    if (status == m.publishedStatus) return;
    const HRESULT hr = CfUpdateSyncProviderStatus(m.connectionKey, status);
    if (FAILED(hr)) {
        LogDebug("CfUpdateSyncProviderStatus failed " + Hex(hr));
        return;
    }
    m.publishedStatus = status;
}

}  // namespace bf::cfapi
