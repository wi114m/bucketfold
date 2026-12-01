#include <windows.h>

#include <sddl.h>
#include <winrt/Windows.Foundation.Collections.h>
#include <winrt/Windows.Foundation.h>
#include <winrt/Windows.Storage.Provider.h>
#include <winrt/Windows.Storage.h>

#include "core/cfapi/sync_root.h"

#include <cstdio>

#include "common/strings.h"

#pragma comment(lib, "windowsapp.lib")

namespace bf::cfapi {
namespace {

using namespace winrt::Windows::Storage;
using namespace winrt::Windows::Storage::Provider;

std::wstring CurrentUserSid() {
    HANDLE token = nullptr;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token)) return L"S-0";
    DWORD size = 0;
    GetTokenInformation(token, TokenUser, nullptr, 0, &size);
    std::vector<BYTE> buffer(size);
    std::wstring result = L"S-0";
    if (size && GetTokenInformation(token, TokenUser, buffer.data(), size, &size)) {
        LPWSTR sid = nullptr;
        if (ConvertSidToStringSidW(reinterpret_cast<TOKEN_USER*>(buffer.data())->User.Sid, &sid)) {
            result = sid;
            LocalFree(sid);
        }
    }
    CloseHandle(token);
    return result;
}

std::wstring Sanitize(std::wstring_view s) {
    std::wstring out(s);
    for (auto& c : out) {
        if (c == L'!') c = L'_';
    }
    return out;
}

Error WinRtError(const char* what, const winrt::hresult_error& e) {
    char code[16];
    std::snprintf(code, sizeof code, "0x%08lX", static_cast<unsigned long>(e.code().value));
    return Error{ErrorKind::Internal, std::string(what) + " failed: " + WideToUtf8(e.message()) + " (" + code + ")"};
}

}  // namespace

std::wstring MakeSyncRootId(std::wstring_view provider, std::wstring_view account) {
    return Sanitize(provider) + L"!" + CurrentUserSid() + L"!" + Sanitize(account);
}

Status RegisterSyncRoot(const SyncRootInfo& in) {
    try {
        StorageProviderSyncRootInfo info;
        info.Id(in.id);
        info.Path(StorageFolder::GetFolderFromPathAsync(in.path).get());
        info.DisplayNameResource(in.displayName);
        info.IconResource(in.iconResource);
        info.Version(in.version);

        // Full hydration: an open() completes only once the whole file is local, so apps never
        // see a partially downloaded file. Population Full: the platform asks us for a folder's
        // contents (FETCH_PLACEHOLDERS) the first time it is enumerated, which gives lazy
        // loading of deep trees. (AlwaysFull would require creating every placeholder upfront.)
        info.HydrationPolicy(StorageProviderHydrationPolicy::Full);
        info.HydrationPolicyModifier(StorageProviderHydrationPolicyModifier::None);
        info.PopulationPolicy(StorageProviderPopulationPolicy::Full);
        info.InSyncPolicy(StorageProviderInSyncPolicy::Default);
        info.HardlinkPolicy(StorageProviderHardlinkPolicy::None);
        info.ShowSiblingsAsGroup(false);
        info.AllowPinning(true);  // "Always keep on this device"

        StorageProviderSyncRootManager::Register(info);
        return {};
    } catch (const winrt::hresult_error& e) {
        return WinRtError("StorageProviderSyncRootManager::Register", e);
    }
}

Status UnregisterSyncRoot(const std::wstring& id) {
    try {
        StorageProviderSyncRootManager::Unregister(id);
        return {};
    } catch (const winrt::hresult_error& e) {
        return WinRtError("StorageProviderSyncRootManager::Unregister", e);
    }
}

Result<std::vector<std::wstring>> ListSyncRootIds(std::wstring_view providerPrefix) {
    try {
        std::vector<std::wstring> ids;
        for (const auto& root : StorageProviderSyncRootManager::GetCurrentSyncRoots()) {
            std::wstring id(root.Id());
            if (id.starts_with(providerPrefix)) ids.push_back(std::move(id));
        }
        return ids;
    } catch (const winrt::hresult_error& e) {
        return WinRtError("StorageProviderSyncRootManager::GetCurrentSyncRoots", e);
    }
}

Result<std::wstring> GetSyncRootIcon(const std::wstring& id) {
    try {
        return std::wstring(StorageProviderSyncRootManager::GetSyncRootInformationForId(id).IconResource());
    } catch (const winrt::hresult_error& e) {
        return WinRtError("StorageProviderSyncRootManager::GetSyncRootInformationForId", e);
    }
}

Result<bool> IsSyncRootRegistered(const std::wstring& id) {
    auto ids = ListSyncRootIds(id);
    if (!ids) return std::move(ids).error();
    for (const auto& x : *ids) {
        if (x == id) return true;
    }
    return false;
}

}  // namespace bf::cfapi
