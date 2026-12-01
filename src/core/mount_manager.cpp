#include <windows.h>

#include <shlobj.h>

#include "core/mount_manager.h"

#include "common/log.h"
#include "common/strings.h"
#include "common/version.h"
#include "core/cfapi/sync_root.h"

namespace bf {
namespace {

constexpr wchar_t kProviderName[] = L"Bucketfold";

std::wstring KnownFolder(REFKNOWNFOLDERID id) {
    PWSTR path = nullptr;
    std::wstring result;
    if (SUCCEEDED(SHGetKnownFolderPath(id, 0, nullptr, &path))) result = path;
    CoTaskMemFree(path);
    return result;
}

std::wstring ExePath() {
    std::wstring path(MAX_PATH, L'\0');
    for (;;) {
        const DWORD n = GetModuleFileNameW(nullptr, path.data(), static_cast<DWORD>(path.size()));
        if (n < path.size()) {
            path.resize(n);
            return path;
        }
        path.resize(path.size() * 2);
    }
}

}  // namespace

MountManager::~MountManager() {
    {
        std::lock_guard lock(mutex_);
        stopping_ = true;
    }
    statusCv_.notify_all();
    if (statusThread_.joinable()) statusThread_.join();
    UnmountAll();
}

void MountManager::StatusLoop() {
    std::unique_lock lock(mutex_);
    while (!stopping_) {
        for (auto& [id, m] : mounts_) {
            if (m.provider) m.provider->PublishStatus();
        }
        statusCv_.wait_for(lock, std::chrono::seconds(2), [this] { return stopping_; });
    }
}

void MountManager::SetPaused(bool paused) {
    paused_ = paused;
    std::lock_guard lock(mutex_);
    for (auto& [id, m] : mounts_) {
        if (m.provider) m.provider->SetPaused(paused);
    }
}

std::wstring MountManager::DataDirectory() {
    return KnownFolder(FOLDERID_LocalAppData) + L"\\Bucketfold";
}

std::wstring MountManager::DisplayNameFor(const config::Profile& p) {
    return std::wstring(kProviderName) + L" - " + Utf8ToWide(p.name);
}

std::wstring MountManager::LocalPathFor(const config::Profile& p) {
    if (!p.localPath.empty()) return Utf8ToWide(p.localPath);
    return KnownFolder(FOLDERID_Profile) + L"\\" + DisplayNameFor(p);
}

std::wstring MountManager::SyncRootIdFor(const config::Profile& p) {
    return cfapi::MakeSyncRootId(kProviderName, Utf8ToWide(p.id));
}

std::wstring MountManager::StateDbPathFor(const config::Profile& p) {
    return DataDirectory() + L"\\state\\" + Utf8ToWide(p.id) + L".db";
}

Status MountManager::EnsureRegistered(const config::Profile& p) {
    const std::wstring path = LocalPathFor(p);
    if (!CreateDirectoryW(path.c_str(), nullptr) && GetLastError() != ERROR_ALREADY_EXISTS) {
        return Error{ErrorKind::Internal, "cannot create " + WideToUtf8(path) + ": " + Win32Message(GetLastError())};
    }
    const std::wstring id = SyncRootIdFor(p);
    auto registered = cfapi::IsSyncRootRegistered(id);
    if (!registered) return std::move(registered).error();
    const std::wstring icon = ExePath() + L",0";
    if (*registered) {
        // Registered by a build in another location (e.g. before installing): point the
        // navigation pane icon at this program. Registering again updates the entry.
        auto current = cfapi::GetSyncRootIcon(id);
        if (!current || CompareStringOrdinal(current->c_str(), -1, icon.c_str(), -1, TRUE) == CSTR_EQUAL) return {};
        cfapi::SyncRootInfo info{id, path, DisplayNameFor(p), icon, Utf8ToWide(kVersion)};
        if (auto st = cfapi::RegisterSyncRoot(info); !st) {
            LogWarn("could not update the registration of '" + p.name + "': " + st.error().ToString());
        } else {
            LogInfo("updated sync root registration of '" + p.name + "' (program moved)");
        }
        return {};
    }
    cfapi::SyncRootInfo info{id, path, DisplayNameFor(p), icon, Utf8ToWide(kVersion)};
    if (auto st = cfapi::RegisterSyncRoot(info); !st) return st;
    LogInfo("registered sync root for profile '" + p.name + "' at " + WideToUtf8(path));
    return {};
}

Status MountManager::Forget(const config::Profile& p) {
    const std::wstring id = SyncRootIdFor(p);
    auto registered = cfapi::IsSyncRootRegistered(id);
    if (registered && *registered) {
        if (auto st = cfapi::UnregisterSyncRoot(id); !st) return st;
    }
    const std::wstring db = StateDbPathFor(p);
    for (const wchar_t* suffix : {L"", L"-wal", L"-shm"}) DeleteFileW((db + suffix).c_str());
    return {};
}

Status MountManager::Mount(const config::Profile& profile) {
    {
        std::lock_guard lock(mutex_);
        if (auto it = mounts_.find(profile.id); it != mounts_.end() && it->second.provider) return {};
    }
    auto fail = [&](Error e) -> Status {
        LogError("profile '" + profile.name + "' not mounted: " + e.ToString());
        std::lock_guard lock(mutex_);
        mounts_[profile.id] = Mount_{profile, nullptr, e.ToString()};
        return e;
    };

    config::S3Keys keys;
    if (!profile.IsDemo()) {
        auto loaded = config::LoadKeys(profile.id);
        if (!loaded) return fail(std::move(loaded).error());
        keys = std::move(*loaded);
    }
    auto storage = factory_(profile, keys);
    if (!storage) return fail(std::move(storage).error());
    if (auto st = EnsureRegistered(profile); !st) return fail(std::move(st).error());

    cfapi::ProviderOptions options;
    options.trashRetentionDays = profile.trashRetentionDays;
    options.stateDbPath = StateDbPathFor(profile);
    auto provider = std::make_unique<cfapi::CloudProvider>(LocalPathFor(profile), std::move(*storage), options);
    if (auto st = provider->Connect(); !st) return fail(std::move(st).error());

    if (paused_) provider->SetPaused(true);
    LogInfo("mounted profile '" + profile.name + "' at " + WideToUtf8(LocalPathFor(profile)));
    std::lock_guard lock(mutex_);
    mounts_[profile.id] = Mount_{profile, std::move(provider), {}};
    if (!statusThread_.joinable()) statusThread_ = std::thread([this] { StatusLoop(); });
    return {};
}

size_t MountManager::MountAll(const config::AppConfig& config) {
    size_t mounted = 0;
    for (const auto& p : config.profiles) {
        if (!p.enabled) continue;
        if (Mount(p)) ++mounted;
    }
    return mounted;
}

void MountManager::Unmount(const std::string& profileId) {
    std::unique_ptr<cfapi::CloudProvider> provider;
    {
        std::lock_guard lock(mutex_);
        auto it = mounts_.find(profileId);
        if (it == mounts_.end()) return;
        provider = std::move(it->second.provider);
        mounts_.erase(it);
    }
    if (provider) provider->Disconnect();  // outside the lock: waits for running operations
}

void MountManager::UnmountAll() {
    std::map<std::string, Mount_> all;
    {
        std::lock_guard lock(mutex_);
        all.swap(mounts_);
    }
    for (auto& [id, m] : all) {
        if (m.provider) m.provider->Disconnect();
    }
}

std::vector<MountState> MountManager::States() {
    std::lock_guard lock(mutex_);
    std::vector<MountState> out;
    for (auto& [id, m] : mounts_) {
        MountState s{m.profile, LocalPathFor(m.profile), m.provider != nullptr, m.error, {}};
        if (m.provider) s.status = m.provider->GetStatus();
        out.push_back(std::move(s));
    }
    return out;
}

void MountManager::RetryNow() {
    std::lock_guard lock(mutex_);
    for (auto& [id, m] : mounts_) {
        if (m.provider) m.provider->RetryNow();
    }
}

}  // namespace bf
