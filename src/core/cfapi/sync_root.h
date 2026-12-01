#pragma once

// Sync root registration via Windows.Storage.Provider.StorageProviderSyncRootManager.
// This (not the lower-level CfRegisterSyncRoot) is what gives the folder its Explorer
// integration: display name, icon, navigation pane entry, status column, context menu.
//
// Calls need COM initialized on the calling thread (multi-threaded apartment), because
// StorageFolder::GetFolderFromPathAsync(...).get() must not block an STA thread.

#include <string>
#include <string_view>
#include <vector>

#include "common/result.h"

namespace bf::cfapi {

struct SyncRootInfo {
    std::wstring id;            // MakeSyncRootId()
    std::wstring path;          // existing folder on an NTFS volume, not inside another sync root
    std::wstring displayName;   // shown in the navigation pane
    std::wstring iconResource;  // "C:\\path\\bucketfold.exe,0"
    std::wstring version;
};

// "<provider>!<user SID>!<account>": the format Windows requires. '!' in the parts is replaced.
std::wstring MakeSyncRootId(std::wstring_view provider, std::wstring_view account);

Status RegisterSyncRoot(const SyncRootInfo& info);
Status UnregisterSyncRoot(const std::wstring& id);
Result<bool> IsSyncRootRegistered(const std::wstring& id);
// IconResource of a registered sync root (to notice that the program moved, e.g. after install).
Result<std::wstring> GetSyncRootIcon(const std::wstring& id);
Result<std::vector<std::wstring>> ListSyncRootIds(std::wstring_view providerPrefix);

}  // namespace bf::cfapi
