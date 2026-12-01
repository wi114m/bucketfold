#include "core/cfapi/cfapi_include.h"

#include "core/cfapi/sync_engine.h"

#include <vector>

#include "common/log.h"
#include "common/strings.h"
#include "core/cfapi/cf_util.h"
#include "core/cfapi/names.h"
#include "core/cfapi/placeholder_identity.h"
#include "storage/crypto.h"
#include "storage/upload_source.h"
#include "sync/conflict.h"
#include "sync/remote_ops.h"

namespace bf::cfapi {
namespace {

struct HandleCloser {
    void operator()(HANDLE h) const {
        if (h && h != INVALID_HANDLE_VALUE) CloseHandle(h);
    }
};
using UniqueHandle = std::unique_ptr<void, HandleCloser>;

bool Valid(const UniqueHandle& h) {
    return h.get() != INVALID_HANDLE_VALUE;
}

Error OpenError(const std::wstring& path, DWORD err) {
    Error e{err == ERROR_SHARING_VIOLATION || err == ERROR_LOCK_VIOLATION ? ErrorKind::Busy : ErrorKind::Internal,
            "cannot open " + WideToUtf8(path) + ": " + Win32Message(err)};
    e.win32 = err;
    return e;
}

std::string ParentPrefix(const std::string& key) {
    std::string k = key;
    if (!k.empty() && k.back() == '/') k.pop_back();
    const size_t slash = k.find_last_of('/');
    return slash == std::string::npos ? std::string{} : k.substr(0, slash + 1);
}

std::wstring ParentDir(const std::wstring& path) {
    return path.substr(0, path.find_last_of(L'\\'));
}

std::wstring FileName(const std::wstring& path) {
    return path.substr(path.find_last_of(L'\\') + 1);
}

std::optional<PlaceholderIdentity> ReadIdentity(HANDLE h) {
    std::vector<BYTE> buffer(sizeof(CF_PLACEHOLDER_BASIC_INFO) + kMaxIdentitySize);
    DWORD returned = 0;
    if (FAILED(CfGetPlaceholderInfo(h, CF_PLACEHOLDER_INFO_BASIC, buffer.data(), static_cast<DWORD>(buffer.size()),
                                    &returned))) {
        return std::nullopt;
    }
    const auto* info = reinterpret_cast<const CF_PLACEHOLDER_BASIC_INFO*>(buffer.data());
    return DecodeIdentity(info->FileIdentity, info->FileIdentityLength);
}

CF_FS_METADATA MetadataOf(const storage::ObjectInfo& o) {
    CF_FS_METADATA m{};
    const LARGE_INTEGER t = ToFileTime(o.lastModified);
    m.BasicInfo.CreationTime = m.BasicInfo.LastWriteTime = m.BasicInfo.LastAccessTime = m.BasicInfo.ChangeTime = t;
    m.BasicInfo.FileAttributes = FILE_ATTRIBUTE_NORMAL;
    m.FileSize = Li(static_cast<int64_t>(o.size));
    return m;
}

Result<std::string> Md5Of(storage::IUploadSource& source) {
    crypto::Md5 md5;
    std::vector<char> buffer(1 << 20);
    for (uint64_t offset = 0; offset < source.Size();) {
        auto n = source.ReadAt(offset, std::span(buffer.data(), buffer.size()));
        if (!n) return std::move(n).error();
        if (*n == 0) break;
        md5.Update(buffer.data(), *n);
        offset += *n;
    }
    return md5.FinishHex();
}

// Copies the open file's content to a new file (fails if `to` exists).
Status CopyContent(HANDLE from, const std::wstring& to) {
    UniqueHandle out(CreateFileW(to.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr));
    if (!Valid(out)) return OpenError(to, GetLastError());
    LARGE_INTEGER zero{};
    SetFilePointerEx(from, zero, nullptr, FILE_BEGIN);
    std::vector<char> buffer(1 << 20);
    for (;;) {
        DWORD read = 0;
        if (!ReadFile(from, buffer.data(), static_cast<DWORD>(buffer.size()), &read, nullptr)) {
            return Error{ErrorKind::Internal, "read failed: " + Win32Message(GetLastError())};
        }
        if (read == 0) return {};
        DWORD written = 0;
        if (!WriteFile(out.get(), buffer.data(), read, &written, nullptr) || written != read) {
            return Error{ErrorKind::Internal, "write failed: " + Win32Message(GetLastError())};
        }
    }
}

}  // namespace

SyncEngine::SyncEngine(std::wstring root, std::shared_ptr<storage::IStorageProvider> storage, sync::StateDb& db,
                       EngineOptions options, std::function<void(const sync::Op&)> enqueue)
    : root_(std::move(root)), storage_(std::move(storage)), db_(db), options_(options), enqueue_(std::move(enqueue)) {}

std::wstring SyncEngine::LocalPath(const std::string& key) const {
    std::wstring rel = Utf8ToWide(key);
    if (!rel.empty() && rel.back() == L'/') rel.pop_back();
    for (auto& c : rel) {
        if (c == L'/') c = L'\\';
    }
    return rel.empty() ? root_ : root_ + L"\\" + rel;
}

Status SyncEngine::Execute(const sync::Op& op) {
    switch (op.type) {
        case sync::OpType::Upload: return Upload(op.key);
        case sync::OpType::Folder: return Folder(op.key);
        case sync::OpType::Delete: return Delete(op.key, op.isDirectory);
        case sync::OpType::Move: return Move(op);
        case sync::OpType::Refresh: return Refresh(op.key);
    }
    return Error{ErrorKind::InvalidArgument, "unknown operation"};
}

Status SyncEngine::EnsureParentFolder(const std::string& key) {
    const std::string parent = ParentPrefix(key);
    return parent.empty() ? Status{} : Folder(parent);
}

Status SyncEngine::Folder(const std::string& prefix) {
    const std::wstring path = LocalPath(prefix);
    const auto st = GetPathState(path);
    if (!st || !st->IsDirectory()) return {};  // gone again
    if (st->IsPlaceholder()) {
        if (!st->IsInSync()) {  // e.g. its contents changed; the folder itself has nothing to upload
            UniqueHandle h(CreateFileW(path.c_str(), FILE_WRITE_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                       nullptr, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, nullptr));
            if (Valid(h)) CfSetInSyncState(h.get(), CF_IN_SYNC_STATE_IN_SYNC, CF_SET_IN_SYNC_FLAG_NONE, nullptr);
        }
        return {};
    }
    if (auto s = EnsureParentFolder(prefix); !s) return s;

    // S3 has no folders. A zero-byte "name/" marker object keeps an empty folder visible.
    storage::StringUploadSource empty({});
    if (auto put = storage_->Put(prefix, empty); !put) return std::move(put).error();

    UniqueHandle h(CreateFileW(path.c_str(), FILE_READ_ATTRIBUTES | FILE_WRITE_ATTRIBUTES,
                               FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
                               FILE_FLAG_BACKUP_SEMANTICS, nullptr));
    if (!Valid(h)) return OpenError(path, GetLastError());
    const auto identity = EncodeIdentity({true, prefix, {}});
    // Without ENABLE_ON_DEMAND_POPULATION the converted folder counts as fully populated: its
    // contents are local, so the platform will not ask us to list it.
    const HRESULT hr = CfConvertToPlaceholder(h.get(), identity.data(), static_cast<DWORD>(identity.size()),
                                              CF_CONVERT_FLAG_MARK_IN_SYNC, nullptr, nullptr);
    if (FAILED(hr)) LogWarn("folder " + prefix + " created but not converted to a placeholder: " + Hex(hr));
    LogInfo("created folder " + prefix);
    return {};
}

Status SyncEngine::Upload(const std::string& key) {
    const std::wstring path = LocalPath(key);
    const auto st = GetPathState(path);
    if (!st || st->IsDirectory()) return {};                // deleted or replaced since it was queued
    if (st->IsPlaceholder() && st->IsInSync()) return {};   // already uploaded (duplicate event)
    if (st->IsPlaceholder() && st->IsPartial()) return {};  // no local data
    if (auto s = EnsureParentFolder(key); !s) return s;

    // Deny writers while we read the file (MD5, SHA-256, send) and mark it in sync, so what is
    // uploaded is exactly what is on disk. Readers may continue.
    UniqueHandle h(CreateFileW(path.c_str(), GENERIC_READ | FILE_WRITE_ATTRIBUTES, FILE_SHARE_READ, nullptr,
                               OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr));
    if (!Valid(h)) {
        const DWORD err = GetLastError();
        if (err == ERROR_FILE_NOT_FOUND || err == ERROR_PATH_NOT_FOUND) return {};
        return OpenError(path, err);
    }
    LARGE_INTEGER size{};
    GetFileSizeEx(h.get(), &size);
    storage::FileUploadSource source(h.get(), static_cast<uint64_t>(size.QuadPart));

    // --- conflict check: has the server moved on from the version this file was based on?
    sync::BaseVersion base;
    if (st->IsPlaceholder()) {
        if (auto id = ReadIdentity(h.get())) base.etag = id->etag;
    }
    if (auto item = db_.GetItem(key)) {
        if (base.etag.empty()) base.etag = item->etag;
        base.lastModified = item->lastModified;
    }
    auto remote = storage_->Head(key);
    if (!remote && remote.error().kind != ErrorKind::NotFound) return std::move(remote).error();
    if (remote && sync::RemoteChangedSince(base, *remote)) {
        // Same bytes after all? (e.g. we crashed after uploading but before marking it in sync)
        bool same = false;
        if (sync::IsMd5Etag(remote->etag) && static_cast<uint64_t>(size.QuadPart) == remote->size) {
            auto md5 = Md5Of(source);
            if (!md5) return std::move(md5).error();
            same = EqualsIgnoreCaseAscii(*md5, remote->etag);
        }
        if (!same) return ResolveConflict(h.release(), path, key, *remote, st->IsPlaceholder());
        LogInfo("upload " + key + ": server already has this content");
        const auto identity = EncodeIdentity({false, key, remote->etag});
        const HRESULT hr =
            st->IsPlaceholder()
                ? CfUpdatePlaceholder(h.get(), nullptr, identity.data(), static_cast<DWORD>(identity.size()), nullptr, 0,
                                      CF_UPDATE_FLAG_MARK_IN_SYNC, nullptr, nullptr)
                : CfConvertToPlaceholder(h.get(), identity.data(), static_cast<DWORD>(identity.size()),
                                         CF_CONVERT_FLAG_MARK_IN_SYNC, nullptr, nullptr);
        if (FAILED(hr)) LogWarn("could not mark " + key + " in sync: " + Hex(hr));
        LogIfFailed(db_.UpsertItem({key, remote->etag, remote->size, remote->lastModified, sync::ItemStatus::InSync}), "sync state");
        return {};
    }

    // --- upload
    const auto started = std::chrono::steady_clock::now();
    Result<storage::PutResult> put = Error{ErrorKind::Internal, "not started"};
    if (source.Size() > options_.multipartThreshold) {
        int lastDecile = -1;
        put = storage_->MultipartUpload(key, source, options_.partSize, [&](uint64_t done, uint64_t total) {
            const int decile = static_cast<int>(done * 10 / std::max<uint64_t>(total, 1));
            if (decile != lastDecile) {
                LogInfo("uploading " + key + ": " + std::to_string(decile * 10) + "%");
                lastDecile = decile;
            }
            return true;
        });
    } else {
        put = storage_->Put(key, source);
    }
    if (!put) return std::move(put).error();

    const auto identity = EncodeIdentity({false, key, put->etag});
    const HRESULT hr =
        st->IsPlaceholder()  // an edited cloud file: new ETag, in sync again
            ? CfUpdatePlaceholder(h.get(), nullptr, identity.data(), static_cast<DWORD>(identity.size()), nullptr, 0,
                                  CF_UPDATE_FLAG_MARK_IN_SYNC, nullptr, nullptr)
            : CfConvertToPlaceholder(h.get(), identity.data(), static_cast<DWORD>(identity.size()),  // a new file
                                     CF_CONVERT_FLAG_MARK_IN_SYNC, nullptr, nullptr);
    if (FAILED(hr)) LogWarn("uploaded " + key + " but could not mark it in sync: " + Hex(hr));
    LogIfFailed(db_.UpsertItem({key, put->etag, static_cast<uint64_t>(size.QuadPart), std::chrono::system_clock::now(),
                    sync::ItemStatus::InSync}), "sync state");
    const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - started);
    LogInfo("uploaded " + key + " (" + std::to_string(size.QuadPart) + " bytes, " + std::to_string(ms.count()) + " ms)");
    return {};
}

Status SyncEngine::ResolveConflict(void* rawHandle, const std::wstring& path, const std::string& key,
                                   const storage::ObjectInfo& remote, bool isPlaceholder) {
    UniqueHandle h(static_cast<HANDLE>(rawHandle));
    const std::wstring dir = ParentDir(path);
    const std::wstring conflictName = sync::MakeConflictName(FileName(path), sync::LocalToday(), [&](const std::wstring& n) {
        return GetFileAttributesW((dir + L"\\" + n).c_str()) != INVALID_FILE_ATTRIBUTES;
    });
    const std::wstring conflictPath = dir + L"\\" + conflictName;
    const auto identity = EncodeIdentity({false, key, remote.etag});
    CF_FS_METADATA meta = MetadataOf(remote);

    if (isPlaceholder) {
        // Keep our bytes under the conflict name, then turn the original back into a placeholder
        // of the server version. Dehydrating through CfUpdatePlaceholder needs a handle nobody
        // else shares ("the caller must acquire an exclusive handle", the platform does not check).
        h.reset();
        UniqueHandle x(CreateFileW(path.c_str(), GENERIC_READ | FILE_WRITE_ATTRIBUTES, 0, nullptr, OPEN_EXISTING,
                                   FILE_ATTRIBUTE_NORMAL, nullptr));
        if (!Valid(x)) return OpenError(path, GetLastError());
        if (auto s = CopyContent(x.get(), conflictPath); !s) return s;
        const HRESULT hr = CfUpdatePlaceholder(x.get(), &meta, identity.data(), static_cast<DWORD>(identity.size()),
                                               nullptr, 0, CF_UPDATE_FLAG_DEHYDRATE | CF_UPDATE_FLAG_MARK_IN_SYNC,
                                               nullptr, nullptr);
        if (FAILED(hr)) {
            DeleteFileW(conflictPath.c_str());  // undo, so a retry does not pile up copies
            return Error{ErrorKind::Internal, "conflict on " + key + ": could not restore the server version " + Hex(hr)};
        }
    } else {
        // A new local file collides with an existing object: rename ours (a plain file, so no
        // callbacks) and show the server's object under the original name.
        h.reset();
        if (!MoveFileExW(path.c_str(), conflictPath.c_str(), 0)) return OpenError(path, GetLastError());
        const std::wstring name = FileName(path);
        CF_PLACEHOLDER_CREATE_INFO info{};
        info.RelativeFileName = name.c_str();
        info.FsMetadata = meta;
        info.FileIdentity = identity.data();
        info.FileIdentityLength = static_cast<DWORD>(identity.size());
        info.Flags = CF_PLACEHOLDER_CREATE_FLAG_MARK_IN_SYNC;
        DWORD processed = 0;
        const HRESULT hr = CfCreatePlaceholders(dir.c_str(), &info, 1, CF_CREATE_FLAG_NONE, &processed);
        if (FAILED(hr) || FAILED(info.Result)) {
            LogWarn("conflict on " + key + ": server version not shown locally " + Hex(FAILED(hr) ? hr : info.Result));
        }
    }

    LogIfFailed(db_.UpsertItem({key, remote.etag, remote.size, remote.lastModified, sync::ItemStatus::InSync}), "sync state");
    const std::string relDir = ParentPrefix(key);
    const std::string conflictKey = relDir + WideToUtf8(conflictName);
    LogWarn("CONFLICT " + key + ": changed on the server and locally; local version kept as " + conflictKey);
    enqueue_(sync::Op{0, sync::OpType::Upload, conflictKey});
    return {};
}

Status SyncEngine::Delete(const std::string& key, bool isDirectory) {
    std::string where;
    if (options_.trashRetentionDays > 0) {
        auto trashed = sync::MoveToTrash(*storage_, key, isDirectory, std::chrono::system_clock::now());
        if (!trashed) return std::move(trashed).error();
        where = " -> " + *trashed;
    } else if (auto st = isDirectory ? sync::DeletePrefix(*storage_, key) : storage_->Delete(key); !st) {
        return st;
    }
    if (isDirectory) {
        LogIfFailed(db_.RemovePrefix(key), "sync state");
    } else {
        LogIfFailed(db_.RemoveItem(key), "sync state");
    }
    LogInfo("deleted " + key + where);
    return {};
}

Status SyncEngine::Move(const sync::Op& op) {
    const std::string& from = op.key;
    const std::string& to = op.key2;
    std::vector<std::string> oldKeys;
    std::map<std::string, std::string> newEtags;
    if (op.isDirectory) {
        auto copied = sync::CopyPrefix(*storage_, from, to);
        if (!copied) return std::move(copied).error();
        oldKeys = std::move(copied->sourceKeys);
        newEtags = std::move(copied->newEtags);
    } else {
        auto copied = storage_->Copy(from, to);
        if (copied) {
            oldKeys = {from};
            newEtags[to] = copied->etag;
        } else if (copied.error().kind != ErrorKind::NotFound) {
            return std::move(copied).error();
        }  // NotFound: never uploaded (the watcher uploads the new name) or already moved
    }

    // Placeholders keep the key in their identity and hydration uses it, so point every local
    // placeholder under the new path at its new key before the old objects disappear.
    size_t updated = 0, failed = 0;
    auto update = [&](const std::wstring& path, bool isDir) {
        const std::string key = RelativePathToKey(path.substr(root_.size() + 1)) + (isDir ? "/" : "");
        UniqueHandle h(CreateFileW(path.c_str(), FILE_READ_ATTRIBUTES | FILE_WRITE_ATTRIBUTES,
                                   FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
                                   FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, nullptr));
        if (!Valid(h)) {
            const DWORD err = GetLastError();
            if (err != ERROR_FILE_NOT_FOUND && err != ERROR_PATH_NOT_FOUND) ++failed;  // missing: renamed again
            return;
        }
        std::string etag;
        if (!isDir) {
            if (auto it = newEtags.find(key); it != newEtags.end()) {
                etag = it->second;
            } else if (auto id = ReadIdentity(h.get())) {
                etag = id->etag;
            }
        }
        const auto identity = EncodeIdentity({isDir, key, etag});
        // NONE keeps each item's in-sync state (an edited file stays "needs upload").
        const HRESULT hr = CfUpdatePlaceholder(h.get(), nullptr, identity.data(), static_cast<DWORD>(identity.size()),
                                               nullptr, 0, CF_UPDATE_FLAG_NONE, nullptr, nullptr);
        if (FAILED(hr)) {
            ++failed;
            LogWarn("move: identity update of " + WideToUtf8(path) + " failed " + Hex(hr));
        } else {
            ++updated;
        }
    };

    const std::wstring top = LocalPath(to);
    if (const auto st = GetPathState(top); st && st->IsPlaceholder()) {
        update(top, op.isDirectory);
        if (op.isDirectory && !st->IsPartial()) {
            std::vector<std::wstring> stack{top};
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
                    const PathState cs{fd.dwFileAttributes, CfGetPlaceholderStateFromFindData(&fd)};
                    if (!cs.IsPlaceholder()) continue;  // not uploaded yet: queued separately
                    update(child, cs.IsDirectory());
                    // Never-populated folders (PARTIAL) have no local children to fix.
                    if (cs.IsDirectory() && !cs.IsPartial()) stack.push_back(child);
                } while (FindNextFileW(find, &fd));
                FindClose(find);
            }
        }
    }

    if (failed) {
        // A placeholder still pointing at the old objects can still be opened: keep them.
        LogWarn("move " + from + " -> " + to + ": " + std::to_string(failed) + " identity update(s) failed, old objects kept");
        return {};
    }
    if (auto st = sync::DeleteKeys(*storage_, oldKeys); !st) return st;  // retried; copies are idempotent
    LogIfFailed(db_.MovePrefix(from, to), "sync state");
    LogInfo("moved " + from + " -> " + to + " (" + std::to_string(oldKeys.size()) + " object(s), " +
            std::to_string(updated) + " placeholder(s) updated)");
    return {};
}

Status SyncEngine::Refresh(const std::string& key) {
    const std::wstring path = LocalPath(key);
    const auto st = GetPathState(path);
    if (!st || !st->IsPlaceholder() || st->IsDirectory()) return {};
    if (!st->IsInSync()) return {};  // local edits: the upload's conflict check deals with it

    auto remote = storage_->Head(key);
    if (!remote) {
        if (remote.error().kind != ErrorKind::NotFound) return std::move(remote).error();
        // Deleted on the server. A cloud-only placeholder has nothing worth keeping: remove it.
        // (Our NOTIFY_DELETE then queues a trash move, which finds nothing and succeeds.)
        if (st->IsPartial()) {
            DeleteFileW(path.c_str());
            LogIfFailed(db_.RemoveItem(key), "sync state");
            LogInfo("refresh " + key + ": deleted on the server, removed locally");
        } else {
            LogWarn("refresh " + key + ": deleted on the server; keeping the downloaded local copy");
        }
        return {};
    }
    // Local data (hydrated, in sync) must be thrown away, which needs a handle nobody else
    // shares. A cloud-only placeholder only gets new metadata: no exclusive handle needed, which
    // matters because this runs right after an app tried to open the file and may still hold it.
    const bool dehydrate = st->HasLocalData();
    UniqueHandle h(CreateFileW(path.c_str(), FILE_READ_ATTRIBUTES | FILE_WRITE_ATTRIBUTES,
                               dehydrate ? 0 : FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                               OPEN_EXISTING, FILE_FLAG_OPEN_REPARSE_POINT, nullptr));
    if (!Valid(h)) return OpenError(path, GetLastError());
    if (auto id = ReadIdentity(h.get()); id && id->etag == remote->etag) return {};

    const auto identity = EncodeIdentity({false, key, remote->etag});
    CF_FS_METADATA meta = MetadataOf(*remote);
    const auto flags = CF_UPDATE_FLAG_MARK_IN_SYNC | (dehydrate ? CF_UPDATE_FLAG_DEHYDRATE : CF_UPDATE_FLAG_NONE);
    const HRESULT hr = CfUpdatePlaceholder(h.get(), &meta, identity.data(), static_cast<DWORD>(identity.size()), nullptr,
                                           0, flags, nullptr, nullptr);
    if (FAILED(hr)) return Error{ErrorKind::Internal, "refresh " + key + ": CfUpdatePlaceholder failed " + Hex(hr)};
    LogIfFailed(db_.UpsertItem({key, remote->etag, remote->size, remote->lastModified, sync::ItemStatus::InSync}), "sync state");
    LogInfo("refreshed " + key + " to the server version (" + std::to_string(remote->size) + " bytes)");
    return {};
}

}  // namespace bf::cfapi
