#include "core/cfapi/cfapi_include.h"

#include "core/cfapi/cloud_provider.h"

#include <algorithm>
#include <atomic>
#include <cstdio>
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
#include "sync/remote_ops.h"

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
    std::wstring path;  // for logs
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

HRESULT TransferData(const Request& r, const void* data, int64_t offset, int64_t length, NTSTATUS status) {
    CF_OPERATION_INFO op{};
    op.StructSize = sizeof op;
    op.Type = CF_OPERATION_TYPE_TRANSFER_DATA;
    op.ConnectionKey = r.connectionKey;
    op.TransferKey = r.transferKey;
    op.RequestKey = r.requestKey;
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
    CF_OPERATION_INFO op{};
    op.StructSize = sizeof op;
    op.Type = CF_OPERATION_TYPE_TRANSFER_PLACEHOLDERS;
    op.ConnectionKey = r.connectionKey;
    op.TransferKey = r.transferKey;
    op.RequestKey = r.requestKey;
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

// NOTIFY_DELETE / NOTIFY_RENAME are questions, not notifications: the platform holds the local
// operation until we answer, and STATUS_SUCCESS lets it proceed while an error status makes it
// fail for the user. Every such callback must be answered, otherwise the operation hangs until
// the 60-second timeout.
HRESULT AckDelete(const Request& r, NTSTATUS status) {
    CF_OPERATION_INFO op{};
    op.StructSize = sizeof op;
    op.Type = CF_OPERATION_TYPE_ACK_DELETE;
    op.ConnectionKey = r.connectionKey;
    op.TransferKey = r.transferKey;
    op.RequestKey = r.requestKey;
    CF_OPERATION_PARAMETERS p{};
    p.ParamSize = BF_CF_SIZE_OF_OP_PARAM(AckDelete);
    p.AckDelete.Flags = CF_OPERATION_ACK_DELETE_FLAG_NONE;
    p.AckDelete.CompletionStatus = status;
    return CfExecute(&op, &p);
}

HRESULT AckRename(const Request& r, NTSTATUS status) {
    CF_OPERATION_INFO op{};
    op.StructSize = sizeof op;
    op.Type = CF_OPERATION_TYPE_ACK_RENAME;
    op.ConnectionKey = r.connectionKey;
    op.TransferKey = r.transferKey;
    op.RequestKey = r.requestKey;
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
    ThreadPool pool;          // hydration and population: must stay responsive
    ThreadPool mutations{2};  // remote deletes, copies
    CF_CONNECTION_KEY connectionKey{};
    bool connected = false;
    std::unique_ptr<LocalChangeTracker> tracker;

    std::mutex activeMutex;
    std::map<LONGLONG, std::shared_ptr<std::atomic<bool>>> active;  // TransferKey -> cancel flag

    // Renames whose server-side copy is done, waiting for RENAME_COMPLETION (keyed by the
    // lowercase new full path) to update identities and delete the old objects.
    struct PendingRename {
        bool isDirectory;
        // A rename clears the renamed item's in-sync flag. If it was in sync before, restore it,
        // or the watcher would re-upload an unchanged file. If it had unsaved-to-cloud edits,
        // leave it so they still get uploaded.
        bool wasInSync = false;
        std::string oldKey;  // file key or folder prefix
        std::string newKey;
        std::vector<std::string> oldKeys;            // objects to delete after the move
        std::map<std::string, std::string> newEtags;  // new key -> ETag
    };
    std::mutex renameMutex;
    std::map<std::wstring, PendingRename> pendingRenames;

    ProviderOptions options;

    Impl(std::wstring r, std::shared_ptr<IStorageProvider> s, ProviderOptions o)
        : root(std::move(r)), storage(std::move(s)), pool(o.workerThreads), options(o) {}

    NTSTATUS DeleteRemote(const std::wstring& relative, bool isDirectory);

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

    void Delete(const Request& r, bool isDirectory);
    void Rename(const Request& r, bool isDirectory, bool sourceInScope, bool targetInScope, std::wstring target);
    void FinishRename(PendingRename pending, std::wstring newFullPath);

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

    static void CALLBACK OnNotifyDelete(const CF_CALLBACK_INFO* info, const CF_CALLBACK_PARAMETERS* params) {
        auto* self = static_cast<Impl*>(info->CallbackContext);
        Request r = CopyRequest(info);
        const bool isDir = params->Delete.Flags & CF_CALLBACK_DELETE_FLAG_IS_DIRECTORY;
        if (!self->mutations.Post([self, r, isDir] { self->Delete(r, isDir); })) {
            AckDelete(r, STATUS_CLOUD_FILE_PROVIDER_TERMINATED);
        }
    }

    static void CALLBACK OnNotifyRename(const CF_CALLBACK_INFO* info, const CF_CALLBACK_PARAMETERS* params) {
        auto* self = static_cast<Impl*>(info->CallbackContext);
        Request r = CopyRequest(info);
        const auto flags = params->Rename.Flags;
        // TargetPath is volume-relative like NormalizedPath ("\Users\...").
        std::wstring target = params->Rename.TargetPath ? params->Rename.TargetPath : L"";
        if (!target.empty() && target.front() == L'\\' && info->VolumeDosName) target = info->VolumeDosName + target;
        if (!self->mutations.Post([self, r, flags, target] {
                self->Rename(r, flags & CF_CALLBACK_RENAME_FLAG_IS_DIRECTORY, flags & CF_CALLBACK_RENAME_FLAG_SOURCE_IN_SCOPE,
                             flags & CF_CALLBACK_RENAME_FLAG_TARGET_IN_SCOPE, target);
            })) {
            AckRename(r, STATUS_CLOUD_FILE_PROVIDER_TERMINATED);
        }
    }

    static void CALLBACK OnNotifyRenameCompletion(const CF_CALLBACK_INFO* info, const CF_CALLBACK_PARAMETERS*) {
        auto* self = static_cast<Impl*>(info->CallbackContext);
        std::wstring newPath = info->VolumeDosName ? info->VolumeDosName : L"";
        if (info->NormalizedPath) newPath += info->NormalizedPath;
        std::optional<PendingRename> pending;
        {
            std::lock_guard lock(self->renameMutex);
            auto it = self->pendingRenames.find(Lower(newPath));
            if (it == self->pendingRenames.end()) return;
            pending = std::move(it->second);
            self->pendingRenames.erase(it);
        }
        self->mutations.Post([self, p = std::move(*pending), newPath]() mutable { self->FinishRename(std::move(p), newPath); });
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
        if (result.error().kind == ErrorKind::PreconditionFailed) {
            LogWarn("hydration of " + id->key + ": object changed on the server since the placeholder was created");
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

    std::vector<storage::ObjectInfo> files;
    std::vector<std::string> dirs;
    storage::ListRequest list{prefix, "/", {}, 1000};
    do {
        if (r.cancelled->load()) return;
        auto page = storage->List(list);
        if (!page) {
            LogError("listing '" + prefix + "' failed: " + page.error().ToString());
            TransferPlaceholders(r, nullptr, 0, ToNtStatus(page.error()));
            return;
        }
        files.insert(files.end(), page->objects.begin(), page->objects.end());
        dirs.insert(dirs.end(), page->commonPrefixes.begin(), page->commonPrefixes.end());
        list.continuationToken = page->isTruncated ? page->nextContinuationToken : std::string{};
    } while (!list.continuationToken.empty());

    // Build all entries first: CF_PLACEHOLDER_CREATE_INFO points into names/identities, so those
    // must not move until CfExecute returns.
    struct Entry {
        std::wstring name;
        std::vector<uint8_t> identity;
        bool isDirectory;
        int64_t size;
        LARGE_INTEGER time;
    };
    std::vector<Entry> entries;
    entries.reserve(dirs.size() + files.size());
    std::set<std::wstring> seen;  // NTFS names are case-insensitive: "A.txt" and "a.txt" collide
    size_t skipped = 0;

    auto add = [&](std::string_view segment, std::string key, std::string etag, bool isDir, int64_t size,
                   TimePoint modified) {
        auto name = KeySegmentToFileName(segment);
        if (!name) {
            LogWarn("skipping '" + key + "': not a valid Windows file name");
            ++skipped;
            return;
        }
        std::wstring upper = *name;
        CharUpperBuffW(upper.data(), static_cast<DWORD>(upper.size()));
        if (!seen.insert(upper).second) {
            LogWarn("skipping '" + key + "': differs from another entry only by letter case");
            ++skipped;
            return;
        }
        auto identity = EncodeIdentity({isDir, key, std::move(etag)});
        if (identity.empty()) {
            LogWarn("skipping '" + key + "': key too long for a placeholder identity");
            ++skipped;
            return;
        }
        entries.push_back({std::move(*name), std::move(identity), isDir, size, ToFileTime(modified)});
    };

    for (const auto& d : dirs) {  // "photos/2024/" -> "2024"
        if (prefix.empty() && d == sync::kTrashPrefix) continue;  // the bucket trash is not shown
        std::string_view segment = std::string_view(d).substr(prefix.size());
        if (!segment.empty() && segment.back() == '/') segment.remove_suffix(1);
        add(segment, d, {}, true, 0, {});
    }
    for (const auto& f : files) {
        if (f.key.size() <= prefix.size() || f.key.back() == '/') continue;  // "folder/" marker objects
        add(std::string_view(f.key).substr(prefix.size()), f.key, f.etag, false, static_cast<int64_t>(f.size),
            f.lastModified);
    }

    std::vector<CF_PLACEHOLDER_CREATE_INFO> infos(entries.size());
    for (size_t i = 0; i < entries.size(); ++i) {
        const Entry& e = entries[i];
        CF_PLACEHOLDER_CREATE_INFO& c = infos[i];
        c.RelativeFileName = e.name.c_str();
        c.FsMetadata.BasicInfo.CreationTime = e.time;
        c.FsMetadata.BasicInfo.LastWriteTime = e.time;
        c.FsMetadata.BasicInfo.LastAccessTime = e.time;
        c.FsMetadata.BasicInfo.ChangeTime = e.time;
        c.FsMetadata.BasicInfo.FileAttributes = e.isDirectory ? FILE_ATTRIBUTE_DIRECTORY : FILE_ATTRIBUTE_NORMAL;
        c.FsMetadata.FileSize = Li(e.size);
        c.FileIdentity = e.identity.data();
        c.FileIdentityLength = static_cast<DWORD>(e.identity.size());
        // MARK_IN_SYNC: the placeholder matches the server. Directories are created WITHOUT
        // DISABLE_ON_DEMAND_POPULATION, so opening one triggers FETCH_PLACEHOLDERS for it.
        c.Flags = CF_PLACEHOLDER_CREATE_FLAG_MARK_IN_SYNC;
    }

    if (r.cancelled->load()) return;
    const HRESULT hr = TransferPlaceholders(r, infos.data(), static_cast<DWORD>(infos.size()), STATUS_SUCCESS);
    if (FAILED(hr)) {
        LogError("populate '" + prefix + "': CfExecute(TRANSFER_PLACEHOLDERS) failed " + Hex(hr));
        return;
    }
    size_t failed = 0, createdDirs = 0;
    for (size_t i = 0; i < infos.size(); ++i) {
        if (entries[i].isDirectory) ++createdDirs;
        if (FAILED(infos[i].Result) && infos[i].Result != HRESULT_FROM_WIN32(ERROR_FILE_EXISTS) &&
            infos[i].Result != HRESULT_FROM_WIN32(ERROR_ALREADY_EXISTS)) {
            LogWarn("placeholder '" + WideToUtf8(entries[i].name) + "' failed: " + Hex(infos[i].Result));
            ++failed;
        }
    }
    LogInfo("populated '" + (prefix.empty() ? std::string("/") : prefix) + "': " + std::to_string(createdDirs) +
            " folder(s), " + std::to_string(entries.size() - createdDirs) + " file(s)" +
            (skipped ? ", " + std::to_string(skipped) + " skipped" : "") +
            (failed ? ", " + std::to_string(failed) + " failed" : ""));
}

// Deletes (or moves to the bucket trash) the remote counterpart of a local path. Returns the
// status to answer the platform with.
NTSTATUS CloudProvider::Impl::DeleteRemote(const std::wstring& relative, bool isDirectory) {
    // The key comes from the path, not the identity: the path is what the user sees and deletes.
    const std::string key = RelativePathToKey(relative) + (isDirectory ? "/" : "");
    // A folder deleted in Explorer has its children deleted first (each with its own callback),
    // so this mostly handles the "name/" marker. Objects added on the server meanwhile go too:
    // deleting a folder deletes it in the bucket.
    Status st;
    std::string where;
    if (options.trashRetentionDays > 0) {
        auto trashed = sync::MoveToTrash(*storage, key, isDirectory, std::chrono::system_clock::now());
        if (trashed) {
            where = " -> " + *trashed;
        } else {
            st = std::move(trashed).error();
        }
    } else {
        st = isDirectory ? sync::DeletePrefix(*storage, key) : storage->Delete(key);
    }
    if (!st) {
        // Refuse the local delete so the folder does not silently diverge from the bucket.
        // (Stage 4 queues the remote delete instead, so deleting works offline.)
        LogError("delete " + key + " failed, keeping the local copy: " + st.error().ToString());
        return ToNtStatus(st.error());
    }
    LogInfo("deleted " + key + where);
    return STATUS_SUCCESS;
}

void CloudProvider::Impl::Delete(const Request& r, bool isDirectory) {
    const auto relative = Relative(r.path);
    AckDelete(r, !relative || relative->empty() ? STATUS_SUCCESS : DeleteRemote(*relative, isDirectory));
}

void CloudProvider::Impl::Rename(const Request& r, bool isDirectory, bool sourceInScope, bool targetInScope,
                                 std::wstring target) {
    const auto from = sourceInScope ? Relative(r.path) : std::nullopt;
    const auto to = targetInScope ? Relative(target) : std::nullopt;

    if (from && !from->empty() && !to) {
        // Moved out of the folder (including to the Recycle Bin): gone from the bucket's point of view.
        AckRename(r, DeleteRemote(*from, isDirectory));
        return;
    }
    if (!from || from->empty() || !to) {
        AckRename(r, STATUS_SUCCESS);  // not ours (moved in from elsewhere): the watcher uploads it
        return;
    }

    PendingRename pending;
    pending.isDirectory = isDirectory;
    if (const auto st = GetPathState(r.path)) pending.wasInSync = st->IsPlaceholder() && st->IsInSync();
    pending.oldKey = RelativePathToKey(*from) + (isDirectory ? "/" : "");
    pending.newKey = RelativePathToKey(*to) + (isDirectory ? "/" : "");

    // S3 has no rename: copy now (server-side), delete the old objects once the local rename has
    // completed. If copying fails, the local rename is refused and nothing changes for the user.
    // Note: a folder rename copies every object inside it within the platform's 60-second
    // window; very large folders can time out. Stage 4's queue removes that limit.
    if (isDirectory) {
        auto copied = sync::CopyPrefix(*storage, pending.oldKey, pending.newKey);
        if (!copied) {
            LogError("rename " + pending.oldKey + " -> " + pending.newKey + " failed: " + copied.error().ToString());
            AckRename(r, ToNtStatus(copied.error()));
            return;
        }
        pending.oldKeys = std::move(copied->sourceKeys);
        pending.newEtags = std::move(copied->newEtags);
    } else {
        auto copied = storage->Copy(pending.oldKey, pending.newKey);
        if (!copied) {
            LogError("rename " + pending.oldKey + " -> " + pending.newKey + " failed: " + copied.error().ToString());
            AckRename(r, ToNtStatus(copied.error()));
            return;
        }
        pending.oldKeys = {pending.oldKey};
        pending.newEtags[pending.newKey] = copied->etag;
    }
    {
        std::lock_guard lock(renameMutex);
        pendingRenames[Lower(target)] = pending;
    }
    LogInfo("rename " + pending.oldKey + " -> " + pending.newKey + ": copied");
    if (const HRESULT hr = AckRename(r, STATUS_SUCCESS); FAILED(hr)) {
        LogWarn("ACK_RENAME failed " + Hex(hr) + "; the old objects are kept");
        std::lock_guard lock(renameMutex);
        pendingRenames.erase(Lower(target));
    }
}

void CloudProvider::Impl::FinishRename(PendingRename pending, std::wstring newFullPath) {
    // Placeholders keep the old key in their identity; hydration uses it, so update every
    // placeholder under the new path before the old objects disappear.
    size_t updated = 0, failed = 0;
    auto update = [&](const std::wstring& path, bool isDir, bool markInSync) {
        const auto relative = Relative(path);
        if (!relative) return;
        std::string key = RelativePathToKey(*relative) + (isDir ? "/" : "");
        std::string etag;
        if (!isDir) {
            const auto it = pending.newEtags.find(key);
            if (it != pending.newEtags.end()) etag = it->second;
        }
        HANDLE h = CreateFileW(path.c_str(), FILE_READ_ATTRIBUTES | FILE_WRITE_ATTRIBUTES,
                               FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
                               FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
        if (h == INVALID_HANDLE_VALUE) {
            ++failed;
            LogWarn("rename: cannot open " + WideToUtf8(path) + ": " + Win32Message(GetLastError()));
            return;
        }
        const auto identity = EncodeIdentity({isDir, std::move(key), std::move(etag)});
        const HRESULT hr =
            CfUpdatePlaceholder(h, nullptr, identity.data(), static_cast<DWORD>(identity.size()), nullptr, 0,
                                markInSync ? CF_UPDATE_FLAG_MARK_IN_SYNC : CF_UPDATE_FLAG_NONE, nullptr, nullptr);
        CloseHandle(h);
        if (FAILED(hr)) {
            ++failed;
            LogWarn("rename: identity update of " + WideToUtf8(path) + " failed " + Hex(hr));
        } else {
            ++updated;
        }
    };

    update(newFullPath, pending.isDirectory, pending.wasInSync);
    if (pending.isDirectory) {
        // Walk local placeholders only; folders never populated (PARTIAL) have no local children.
        std::vector<std::wstring> stack{newFullPath};
        while (!stack.empty()) {
            const std::wstring dir = std::move(stack.back());
            stack.pop_back();
            WIN32_FIND_DATAW fd;
            HANDLE find = FindFirstFileExW((dir + L"\\*").c_str(), FindExInfoBasic, &fd, FindExSearchNameMatch,
                                           nullptr, FIND_FIRST_EX_LARGE_FETCH);
            if (find == INVALID_HANDLE_VALUE) continue;
            do {
                const std::wstring_view name = fd.cFileName;
                if (name == L"." || name == L"..") continue;
                const std::wstring child = dir + L"\\" + std::wstring(name);
                const PathState st{fd.dwFileAttributes, CfGetPlaceholderStateFromFindData(&fd)};
                if (!st.IsPlaceholder()) continue;  // not uploaded yet: the watcher handles it
                update(child, st.IsDirectory(), false);  // children keep their own in-sync state
                if (st.IsDirectory() && !st.IsPartial()) stack.push_back(child);
            } while (FindNextFileW(find, &fd));
            FindClose(find);
        }
    }

    if (failed) {
        // Keep the old objects: a placeholder that still points at them can still be opened.
        LogWarn("rename " + pending.oldKey + " -> " + pending.newKey + ": " + std::to_string(failed) +
                " identity update(s) failed, old objects kept");
        return;
    }
    if (auto st = sync::DeleteKeys(*storage, pending.oldKeys); !st) {
        LogWarn("rename " + pending.oldKey + ": deleting old objects failed: " + st.error().ToString());
    }
    LogInfo("renamed " + pending.oldKey + " -> " + pending.newKey + " (" + std::to_string(pending.oldKeys.size()) +
            " object(s), " + std::to_string(updated) + " placeholder(s) updated)");
}

CloudProvider::CloudProvider(std::wstring syncRootPath, std::shared_ptr<storage::IStorageProvider> storage,
                             ProviderOptions options)
    : impl_(std::make_unique<Impl>(std::move(syncRootPath), std::move(storage), options)) {}

CloudProvider::~CloudProvider() {
    Disconnect();
}

Status CloudProvider::Connect() {
    if (impl_->connected) return {};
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
    impl_->root = NormalizePath(impl_->root);
    const HRESULT hr = CfConnectSyncRoot(impl_->root.c_str(), kCallbacks, impl_.get(),
                                         CF_CONNECT_FLAG_REQUIRE_PROCESS_INFO | CF_CONNECT_FLAG_REQUIRE_FULL_FILE_PATH,
                                         &impl_->connectionKey);
    if (FAILED(hr)) {
        Error e{ErrorKind::Internal, "CfConnectSyncRoot failed: " + Win32Message(static_cast<uint32_t>(hr)) + " " + Hex(hr)};
        if (hr == HRESULT_FROM_WIN32(ERROR_CLOUD_FILE_NOT_UNDER_SYNC_ROOT)) {
            e.message += " (the folder is not a registered sync root)";
        }
        return e;
    }
    impl_->connected = true;
    if (impl_->options.trashRetentionDays > 0) {
        impl_->mutations.Post([impl = impl_.get()] {
            auto purged = sync::PurgeTrash(*impl->storage, std::chrono::system_clock::now(),
                                           impl->options.trashRetentionDays);
            if (!purged) {
                LogWarn("trash cleanup failed: " + purged.error().ToString());
            } else if (purged->deleted) {
                LogInfo("trash cleanup: removed " + std::to_string(purged->deleted) + " object(s) older than " +
                        std::to_string(impl->options.trashRetentionDays) + " days");
            }
        });
    }
    impl_->tracker = std::make_unique<LocalChangeTracker>(impl_->root, impl_->storage);
    return impl_->tracker->Start();
}

void CloudProvider::Disconnect() {
    if (!impl_->connected) return;
    if (impl_->tracker) impl_->tracker->Stop();
    // After this returns no new callbacks arrive; outstanding requests are failed by the
    // platform, so our workers' late CfExecute calls just return an error.
    CfDisconnectSyncRoot(impl_->connectionKey);
    impl_->connected = false;
    {
        std::lock_guard lock(impl_->activeMutex);
        for (auto& [key, flag] : impl_->active) flag->store(true);
    }
    impl_->mutations.Shutdown();
    impl_->pool.Shutdown();
}

}  // namespace bf::cfapi
