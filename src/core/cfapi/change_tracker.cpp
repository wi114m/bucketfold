#include "core/cfapi/cfapi_include.h"

#include "core/cfapi/change_tracker.h"

#include <chrono>
#include <map>
#include <mutex>
#include <set>
#include <thread>
#include <vector>

#include "common/log.h"
#include "common/strings.h"
#include "common/thread_pool.h"
#include "core/cfapi/cf_util.h"
#include "core/cfapi/names.h"
#include "core/cfapi/placeholder_identity.h"
#include "storage/upload_source.h"

namespace bf::cfapi {
namespace {

using Clock = std::chrono::steady_clock;
using namespace std::chrono_literals;

constexpr auto kDebounce = 2s;       // quiet time after the last event before uploading
constexpr auto kBusyRetry = 5s;      // file open for writing by someone else
constexpr auto kFailureRetry = 30s;  // upload failed (network); stage 4 adds backoff

struct HandleCloser {
    void operator()(HANDLE h) const {
        if (h && h != INVALID_HANDLE_VALUE) CloseHandle(h);
    }
};
using UniqueHandle = std::unique_ptr<void, HandleCloser>;

std::wstring_view FileName(std::wstring_view relative) {
    const size_t slash = relative.find_last_of(L'\\');
    return slash == std::wstring_view::npos ? relative : relative.substr(slash + 1);
}

std::wstring Parent(std::wstring_view relative) {
    const size_t slash = relative.find_last_of(L'\\');
    return slash == std::wstring_view::npos ? std::wstring{} : std::wstring(relative.substr(0, slash));
}

}  // namespace

struct LocalChangeTracker::Impl {
    std::wstring root;
    std::shared_ptr<storage::IStorageProvider> storage;
    ThreadPool pool{2};  // separate from hydration, so big uploads never block opening files

    std::thread watcher;
    HANDLE stopEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);

    std::mutex mutex;
    std::map<std::wstring, Clock::time_point> due;  // relative path -> when to process
    std::set<std::wstring> inFlight;

    Impl(std::wstring r, std::shared_ptr<storage::IStorageProvider> s) : root(std::move(r)), storage(std::move(s)) {}
    ~Impl() { CloseHandle(stopEvent); }

    std::wstring Full(const std::wstring& relative) const { return relative.empty() ? root : root + L"\\" + relative; }

    void Schedule(const std::wstring& relative, Clock::duration delay) {
        std::lock_guard lock(mutex);
        due[relative] = Clock::now() + delay;  // a new event restarts the debounce timer
    }

    void WatchLoop();
    void DispatchDue();
    void ScanDirectory(const std::wstring& relativeDir);
    void Process(const std::wstring& relative);
    bool EnsureDirectory(const std::wstring& relativeDir);
    void ProcessFile(const std::wstring& relative, const PathState& st);
};

void LocalChangeTracker::Impl::WatchLoop() {
    UniqueHandle dir(CreateFileW(root.c_str(), FILE_LIST_DIRECTORY, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                 nullptr, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OVERLAPPED, nullptr));
    if (dir.get() == INVALID_HANDLE_VALUE) {
        LogError("change watcher: cannot open " + WideToUtf8(root) + ": " + Win32Message(GetLastError()));
        return;
    }
    UniqueHandle ioEvent(CreateEventW(nullptr, TRUE, FALSE, nullptr));
    std::vector<DWORD> buffer(64 * 1024 / sizeof(DWORD));  // DWORD-aligned, as RDCW requires

    for (;;) {
        OVERLAPPED ov{};
        ov.hEvent = ioEvent.get();
        ResetEvent(ioEvent.get());
        const DWORD filter = FILE_NOTIFY_CHANGE_FILE_NAME | FILE_NOTIFY_CHANGE_DIR_NAME | FILE_NOTIFY_CHANGE_SIZE |
                             FILE_NOTIFY_CHANGE_LAST_WRITE;
        if (!ReadDirectoryChangesW(dir.get(), buffer.data(), static_cast<DWORD>(buffer.size() * sizeof(DWORD)), TRUE,
                                   filter, nullptr, &ov, nullptr)) {
            LogError("ReadDirectoryChangesW failed: " + Win32Message(GetLastError()));
            return;
        }

        // Wake up on changes, on stop, and every 500 ms to dispatch debounced paths.
        for (;;) {
            HANDLE handles[] = {stopEvent, ioEvent.get()};
            const DWORD w = WaitForMultipleObjects(2, handles, FALSE, 500);
            if (w == WAIT_OBJECT_0) {
                CancelIoEx(dir.get(), &ov);
                DWORD ignored = 0;
                GetOverlappedResult(dir.get(), &ov, &ignored, TRUE);
                return;
            }
            DispatchDue();
            if (w == WAIT_OBJECT_0 + 1) break;
        }

        DWORD bytes = 0;
        if (!GetOverlappedResult(dir.get(), &ov, &bytes, FALSE)) continue;
        if (bytes == 0) {  // buffer overflow: too many changes at once, rescan everything
            LogWarn("change watcher overflow, rescanning");
            pool.Post([this] { ScanDirectory({}); });
            continue;
        }
        auto* p = reinterpret_cast<const BYTE*>(buffer.data());
        for (;;) {
            const auto* info = reinterpret_cast<const FILE_NOTIFY_INFORMATION*>(p);
            const std::wstring relative(info->FileName, info->FileNameLength / sizeof(wchar_t));
            // Removals and the old name of a rename need nothing here: for placeholders they
            // come as NOTIFY_DELETE / NOTIFY_RENAME, and a never-uploaded file has no remote copy.
            if (info->Action == FILE_ACTION_ADDED || info->Action == FILE_ACTION_MODIFIED ||
                info->Action == FILE_ACTION_RENAMED_NEW_NAME) {
                Schedule(relative, kDebounce);
            }
            if (!info->NextEntryOffset) break;
            p += info->NextEntryOffset;
        }
    }
}

void LocalChangeTracker::Impl::DispatchDue() {
    std::vector<std::wstring> ready;
    {
        std::lock_guard lock(mutex);
        const auto now = Clock::now();
        for (auto it = due.begin(); it != due.end();) {
            if (it->second <= now && !inFlight.contains(it->first)) {
                ready.push_back(it->first);
                inFlight.insert(it->first);
                it = due.erase(it);
            } else {
                ++it;
            }
        }
    }
    for (auto& relative : ready) {
        pool.Post([this, relative] {
            Process(relative);
            std::lock_guard lock(mutex);
            inFlight.erase(relative);
        });
    }
}

void LocalChangeTracker::Impl::ScanDirectory(const std::wstring& relativeDir) {
    // Finds what changed while we were not running. Enumerating an already populated folder
    // does not call back into the provider; folders still PARTIAL (never populated) contain
    // nothing local and are skipped, so the scan never populates the whole bucket.
    WIN32_FIND_DATAW fd;
    HANDLE find = FindFirstFileExW((Full(relativeDir) + L"\\*").c_str(), FindExInfoBasic, &fd,
                                   FindExSearchNameMatch, nullptr, FIND_FIRST_EX_LARGE_FETCH);
    if (find == INVALID_HANDLE_VALUE) return;
    do {
        const std::wstring_view name = fd.cFileName;
        if (name == L"." || name == L"..") continue;
        const std::wstring relative = relativeDir.empty() ? std::wstring(name) : relativeDir + L"\\" + std::wstring(name);
        const PathState st{fd.dwFileAttributes, CfGetPlaceholderStateFromFindData(&fd)};
        if (st.IsDirectory()) {
            if (!st.IsPlaceholder()) {
                Schedule(relative, 0s);
            } else if (!st.IsPartial()) {
                ScanDirectory(relative);
            }
        } else if (!st.IsPlaceholder() || !st.IsInSync()) {
            Schedule(relative, 0s);
        }
    } while (FindNextFileW(find, &fd));
    FindClose(find);
}

void LocalChangeTracker::Impl::Process(const std::wstring& relative) {
    // A local ".bucketfold-trash" in the root would map onto the bucket trash: never upload it.
    constexpr std::wstring_view kTrash = L".bucketfold-trash";
    if (relative.size() >= kTrash.size() &&
        CompareStringOrdinal(relative.c_str(), static_cast<int>(kTrash.size()), kTrash.data(),
                             static_cast<int>(kTrash.size()), TRUE) == CSTR_EQUAL &&
        (relative.size() == kTrash.size() || relative[kTrash.size()] == L'\\')) {
        return;
    }
    const auto st = GetPathState(Full(relative));
    if (!st) return;  // gone (deleted, or a temporary name that was renamed again)
    if (IsIgnoredName(FileName(relative)) || (st->attributes & FILE_ATTRIBUTE_TEMPORARY)) return;
    if (st->IsPlaceholder() && st->IsInSync()) return;

    if (st->IsDirectory()) {
        EnsureDirectory(relative);
        return;
    }
    if (st->IsPlaceholder() && st->IsPartial()) return;  // not hydrated: no local data to upload
    ProcessFile(relative, *st);
}

bool LocalChangeTracker::Impl::EnsureDirectory(const std::wstring& relativeDir) {
    if (relativeDir.empty()) return true;  // the sync root
    const auto st = GetPathState(Full(relativeDir));
    if (!st || !st->IsDirectory()) return false;
    if (st->IsPlaceholder()) {
        if (!st->IsInSync()) {  // e.g. its contents changed; the folder itself has nothing to upload
            UniqueHandle h(CreateFileW(Full(relativeDir).c_str(), FILE_WRITE_ATTRIBUTES,
                                       FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
                                       FILE_FLAG_BACKUP_SEMANTICS, nullptr));
            if (h.get() != INVALID_HANDLE_VALUE) CfSetInSyncState(h.get(), CF_IN_SYNC_STATE_IN_SYNC, CF_SET_IN_SYNC_FLAG_NONE, nullptr);
        }
        return true;
    }
    if (!EnsureDirectory(Parent(relativeDir))) return false;

    // S3 has no folders. A zero-byte "name/" marker object keeps an empty folder visible.
    const std::string prefix = RelativePathToKey(relativeDir) + "/";
    storage::StringUploadSource empty({});
    if (auto put = storage->Put(prefix, empty); !put) {
        LogError("create folder '" + prefix + "' failed: " + put.error().ToString());
        Schedule(relativeDir, kFailureRetry);
        return false;
    }
    UniqueHandle h(CreateFileW(Full(relativeDir).c_str(), FILE_READ_ATTRIBUTES | FILE_WRITE_ATTRIBUTES,
                               FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
                               FILE_FLAG_BACKUP_SEMANTICS, nullptr));
    if (h.get() == INVALID_HANDLE_VALUE) {
        LogWarn("open folder '" + prefix + "': " + Win32Message(GetLastError()));
        return false;
    }
    const auto identity = EncodeIdentity({true, prefix, {}});
    // Without ENABLE_ON_DEMAND_POPULATION the converted folder counts as fully populated: its
    // contents are local, so the platform will not ask us to list it.
    const HRESULT hr = CfConvertToPlaceholder(h.get(), identity.data(), static_cast<DWORD>(identity.size()),
                                              CF_CONVERT_FLAG_MARK_IN_SYNC, nullptr, nullptr);
    if (FAILED(hr)) {
        LogWarn("created folder " + prefix + " but could not convert it to a placeholder: " + Hex(hr));
    } else {
        LogInfo("created folder " + prefix);
    }
    h.reset();
    ScanDirectory(relativeDir);  // files copied in together with the folder
    return true;
}

void LocalChangeTracker::Impl::ProcessFile(const std::wstring& relative, const PathState& st) {
    if (!EnsureDirectory(Parent(relative))) {
        Schedule(relative, kFailureRetry);
        return;
    }
    // Deny writers while we read it twice (hash + send) and mark it in sync, so the uploaded
    // bytes are exactly what is on disk. If someone is still writing, try again later.
    UniqueHandle h(CreateFileW(Full(relative).c_str(), GENERIC_READ | FILE_WRITE_ATTRIBUTES, FILE_SHARE_READ, nullptr,
                               OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr));
    if (h.get() == INVALID_HANDLE_VALUE) {
        const DWORD err = GetLastError();
        if (err == ERROR_FILE_NOT_FOUND || err == ERROR_PATH_NOT_FOUND) return;
        if (err == ERROR_SHARING_VIOLATION || err == ERROR_LOCK_VIOLATION) {
            LogDebug("busy, retrying later: " + WideToUtf8(relative));
            Schedule(relative, kBusyRetry);
        } else {
            LogWarn("cannot open " + WideToUtf8(relative) + ": " + Win32Message(err));
            Schedule(relative, kFailureRetry);
        }
        return;
    }
    LARGE_INTEGER size{};
    GetFileSizeEx(h.get(), &size);

    const std::string key = RelativePathToKey(relative);
    storage::FileUploadSource source(h.get(), static_cast<uint64_t>(size.QuadPart));
    const auto started = Clock::now();
    auto put = storage->Put(key, source);
    if (!put) {
        LogError("upload " + key + " failed: " + put.error().ToString());
        if (put.error().IsRetryable() || put.error().kind == ErrorKind::Internal) Schedule(relative, kFailureRetry);
        return;
    }

    const auto identity = EncodeIdentity({false, key, put->etag});
    HRESULT hr;
    if (st.IsPlaceholder()) {  // an edited file that came from the cloud: new ETag, in sync again
        hr = CfUpdatePlaceholder(h.get(), nullptr, identity.data(), static_cast<DWORD>(identity.size()), nullptr, 0,
                                 CF_UPDATE_FLAG_MARK_IN_SYNC, nullptr, nullptr);
    } else {  // a new local file becomes a (hydrated, in-sync) placeholder
        hr = CfConvertToPlaceholder(h.get(), identity.data(), static_cast<DWORD>(identity.size()),
                                    CF_CONVERT_FLAG_MARK_IN_SYNC, nullptr, nullptr);
    }
    const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - started).count();
    if (FAILED(hr)) {
        LogWarn("uploaded " + key + " but could not mark it in sync: " + Hex(hr));
    } else {
        LogInfo("uploaded " + key + " (" + std::to_string(size.QuadPart) + " bytes, " + std::to_string(ms) + " ms)");
    }
}

LocalChangeTracker::LocalChangeTracker(std::wstring syncRoot, std::shared_ptr<storage::IStorageProvider> storage)
    : impl_(std::make_unique<Impl>(std::move(syncRoot), std::move(storage))) {}

LocalChangeTracker::~LocalChangeTracker() {
    Stop();
}

Status LocalChangeTracker::Start() {
    if (impl_->watcher.joinable()) return {};
    ResetEvent(impl_->stopEvent);
    impl_->watcher = std::thread([this] { impl_->WatchLoop(); });
    impl_->pool.Post([this] { impl_->ScanDirectory({}); });
    return {};
}

void LocalChangeTracker::Stop() {
    SetEvent(impl_->stopEvent);
    if (impl_->watcher.joinable()) impl_->watcher.join();
    impl_->pool.Shutdown();
}

}  // namespace bf::cfapi
