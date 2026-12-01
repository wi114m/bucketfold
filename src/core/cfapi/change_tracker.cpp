#include "core/cfapi/cfapi_include.h"

#include "core/cfapi/change_tracker.h"

#include <chrono>
#include <map>
#include <mutex>
#include <thread>
#include <vector>

#include "common/log.h"
#include "common/strings.h"
#include "core/cfapi/cf_util.h"
#include "core/cfapi/names.h"

namespace bf::cfapi {
namespace {

using Clock = std::chrono::steady_clock;
using namespace std::chrono_literals;

constexpr auto kDebounce = 2s;  // quiet time after the last event before queueing an upload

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

bool IsTrashPath(const std::wstring& relative) {
    // A local ".bucketfold-trash" in the root would map onto the bucket trash: never upload it.
    constexpr std::wstring_view kTrash = L".bucketfold-trash";
    return relative.size() >= kTrash.size() &&
           CompareStringOrdinal(relative.c_str(), static_cast<int>(kTrash.size()), kTrash.data(),
                                static_cast<int>(kTrash.size()), TRUE) == CSTR_EQUAL &&
           (relative.size() == kTrash.size() || relative[kTrash.size()] == L'\\');
}

}  // namespace

struct LocalChangeTracker::Impl {
    std::wstring root;
    std::function<void(const sync::Op&)> enqueue;

    std::thread watcher;
    std::thread scanner;
    HANDLE stopEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);

    std::mutex mutex;
    std::map<std::wstring, Clock::time_point> due;  // relative path -> when to look at it

    Impl(std::wstring r, std::function<void(const sync::Op&)> e) : root(std::move(r)), enqueue(std::move(e)) {}
    ~Impl() { CloseHandle(stopEvent); }

    std::wstring Full(const std::wstring& relative) const { return relative.empty() ? root : root + L"\\" + relative; }

    void Schedule(const std::wstring& relative, Clock::duration delay) {
        std::lock_guard lock(mutex);
        due[relative] = Clock::now() + delay;  // a new event restarts the debounce timer
    }

    void WatchLoop();
    void DispatchDue();
    void ScanDirectory(const std::wstring& relativeDir);
    void Examine(const std::wstring& relative);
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
            ScanDirectory({});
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
            if (it->second <= now) {
                ready.push_back(it->first);
                it = due.erase(it);
            } else {
                ++it;
            }
        }
    }
    for (auto& relative : ready) Examine(relative);  // cheap: FindFirstFile + a queue insert
}

void LocalChangeTracker::Impl::ScanDirectory(const std::wstring& relativeDir) {
    // Finds what changed while we were not running. Enumerating an already populated folder
    // does not call back into the provider; folders still PARTIAL (never populated) contain
    // nothing local and are skipped, so the scan never populates the whole bucket.
    WIN32_FIND_DATAW fd;
    HANDLE find = FindFirstFileExW((Full(relativeDir) + L"\\*").c_str(), FindExInfoBasic, &fd,
                                   FindExSearchNameMatch, nullptr, FIND_FIRST_EX_LARGE_FETCH);
    if (find == INVALID_HANDLE_VALUE) return;
    std::vector<std::wstring> subdirs;
    do {
        const std::wstring_view name = fd.cFileName;
        if (name == L"." || name == L"..") continue;
        const std::wstring relative = relativeDir.empty() ? std::wstring(name) : relativeDir + L"\\" + std::wstring(name);
        const PathState st{fd.dwFileAttributes, CfGetPlaceholderStateFromFindData(&fd)};
        if (st.IsDirectory()) {
            if (!st.IsPlaceholder()) Schedule(relative, 0s);                // a new local folder
            if (!st.IsPlaceholder() || !st.IsPartial()) subdirs.push_back(relative);  // has local content
        } else if (!st.IsPlaceholder() || !st.IsInSync()) {
            Schedule(relative, 0s);
        }
    } while (FindNextFileW(find, &fd));
    FindClose(find);
    for (const auto& d : subdirs) ScanDirectory(d);
}

void LocalChangeTracker::Impl::Examine(const std::wstring& relative) {
    if (IsTrashPath(relative)) return;
    const auto st = GetPathState(Full(relative));
    if (!st) return;  // gone (deleted, or a temporary name that was renamed again)
    if (IsIgnoredName(FileName(relative)) || (st->attributes & FILE_ATTRIBUTE_TEMPORARY)) return;
    if (st->IsPlaceholder() && st->IsInSync()) return;

    const std::string key = RelativePathToKey(relative);
    if (st->IsDirectory()) {
        enqueue(sync::Op{0, sync::OpType::Folder, key + "/"});
    } else if (!(st->IsPlaceholder() && st->IsPartial())) {  // a cloud-only file has no local data
        enqueue(sync::Op{0, sync::OpType::Upload, key});
    }
}

LocalChangeTracker::LocalChangeTracker(std::wstring syncRoot, std::function<void(const sync::Op&)> enqueue)
    : impl_(std::make_unique<Impl>(std::move(syncRoot), std::move(enqueue))) {}

LocalChangeTracker::~LocalChangeTracker() {
    Stop();
}

Status LocalChangeTracker::Start() {
    if (impl_->watcher.joinable()) return {};
    ResetEvent(impl_->stopEvent);
    impl_->watcher = std::thread([this] { impl_->WatchLoop(); });
    impl_->scanner = std::thread([this] { impl_->ScanDirectory({}); });
    return {};
}

void LocalChangeTracker::Stop() {
    SetEvent(impl_->stopEvent);
    if (impl_->scanner.joinable()) impl_->scanner.join();
    if (impl_->watcher.joinable()) impl_->watcher.join();
}

}  // namespace bf::cfapi
