// Settings window (profile list, autostart) and the profile editor.

#include "tray_app.h"

#include <commctrl.h>

#include <algorithm>

#include "common/strings.h"
#include "core/storage_factory.h"
#include "resource.h"

namespace bf::tray {
namespace {

constexpr UINT_PTR kRefreshTimer = 1;

std::string GetText(HWND dlg, int id) {
    const HWND item = GetDlgItem(dlg, id);
    const int len = GetWindowTextLengthW(item);
    std::wstring text(static_cast<size_t>(len) + 1, L'\0');
    GetWindowTextW(item, text.data(), len + 1);
    text.resize(static_cast<size_t>(len));
    std::string utf8 = std::string(TrimAscii(WideToUtf8(text)));
    SecureZeroMemory(text.data(), text.size() * sizeof(wchar_t));  // may be the secret key
    return utf8;
}

void SetText(HWND dlg, int id, const std::string& text) {
    SetDlgItemTextW(dlg, id, Utf8ToWide(text).c_str());
}

void ShowError(HWND owner, const std::string& text) {
    MessageBoxW(owner, Utf8ToWide(text).c_str(), L"Bucketfold", MB_ICONWARNING);
}

// ---------------------------------------------------------------------------------------------
// Profile editor (modal)

struct ProfileDialog {
    TrayApp* app;
    bool isNew;
    config::Profile profile;
};

// Reads the form into `d.profile`; returns the typed keys (nullopt if both key fields are empty).
std::optional<config::S3Keys> ReadForm(HWND dlg, ProfileDialog& d) {
    if (d.isNew) {
        d.profile.name = GetText(dlg, IDC_NAME);
        d.profile.bucket = GetText(dlg, IDC_BUCKET);
    }
    d.profile.endpoint = GetText(dlg, IDC_ENDPOINT);
    d.profile.region = GetText(dlg, IDC_REGION);
    if (d.profile.region.empty()) d.profile.region = "us-east-1";
    if (d.profile.IsDemo() && d.profile.bucket.empty()) d.profile.bucket = "demo";
    d.profile.pathStyle = IsDlgButtonChecked(dlg, IDC_PATHSTYLE) == BST_CHECKED;
    BOOL ok = FALSE;
    const UINT days = GetDlgItemInt(dlg, IDC_TRASHDAYS, &ok, FALSE);
    d.profile.trashRetentionDays = ok ? static_cast<int>(days) : 30;

    config::S3Keys keys{GetText(dlg, IDC_ACCESSKEY), GetText(dlg, IDC_SECRET)};
    if (keys.accessKeyId.empty() && keys.secretAccessKey.empty()) return std::nullopt;
    return keys;
}

// Keys to test with: the typed ones, else the stored ones (editing), else none.
Result<config::S3Keys> KeysForTest(const ProfileDialog& d, const std::optional<config::S3Keys>& typed) {
    if (typed) return *typed;
    if (d.profile.IsDemo()) return config::S3Keys{};
    if (!d.isNew) return config::LoadKeys(d.profile.id);
    return Error{ErrorKind::InvalidArgument, "enter the access key ID and the secret access key"};
}

Status Test(HWND dlg, ProfileDialog& d, const std::optional<config::S3Keys>& typed) {
    SetText(dlg, IDC_TESTRESULT, "Connecting...");
    UpdateWindow(dlg);
    HCURSOR old = SetCursor(LoadCursorW(nullptr, IDC_WAIT));
    Status st = [&]() -> Status {
        auto keys = KeysForTest(d, typed);
        if (!keys) return std::move(keys).error();
        return TestConnection(d.profile, *keys);
    }();
    SetCursor(old);
    SetText(dlg, IDC_TESTRESULT, st ? "Connected: the bucket is reachable with these keys." : st.error().message);
    return st;
}

bool Save(HWND dlg, ProfileDialog& d) {
    auto typed = ReadForm(dlg, d);
    TrayApp& app = *d.app;
    if (d.isNew) {
        std::vector<std::string> ids;
        std::vector<std::wstring> paths;
        for (const auto& p : app.Config().profiles) {
            ids.push_back(p.id);
            paths.push_back(MountManager::LocalPathFor(p));
        }
        d.profile.id = config::MakeProfileId(d.profile.name, ids);
        if (auto st = config::ValidateNewProfile(app.Config(), d.profile, MountManager::LocalPathFor(d.profile), paths); !st) {
            ShowError(dlg, st.error().message);
            return false;
        }
        if (!typed && !d.profile.IsDemo()) {
            ShowError(dlg, "Enter the access key ID and the secret access key.");
            return false;
        }
    } else if (auto st = config::ValidateProfile(d.profile); !st) {
        ShowError(dlg, st.error().message);
        return false;
    }
    if (typed && (typed->accessKeyId.empty() || typed->secretAccessKey.empty())) {
        ShowError(dlg, "Enter both the access key ID and the secret access key (or leave both empty to keep the stored ones).");
        return false;
    }

    if (auto st = Test(dlg, d, typed); !st) {
        const std::wstring question = L"The connection test failed:\n\n" + Utf8ToWide(st.error().message) +
                                      L"\n\nSave the profile anyway?";
        if (MessageBoxW(dlg, question.c_str(), L"Bucketfold", MB_ICONWARNING | MB_YESNO | MB_DEFBUTTON2) != IDYES) {
            return false;
        }
    }
    const std::optional<config::S3Keys> keysToStore = d.profile.IsDemo() ? std::nullopt : typed;
    Status st = d.isNew ? app.AddProfile(d.profile, keysToStore) : app.UpdateProfile(d.profile, keysToStore);
    if (!st) {
        ShowError(dlg, st.error().message);
        return false;
    }
    return true;
}

INT_PTR CALLBACK ProfileProc(HWND dlg, UINT msg, WPARAM wParam, LPARAM lParam) {
    auto* d = reinterpret_cast<ProfileDialog*>(GetWindowLongPtrW(dlg, DWLP_USER));
    switch (msg) {
        case WM_INITDIALOG: {
            d = reinterpret_cast<ProfileDialog*>(lParam);
            SetWindowLongPtrW(dlg, DWLP_USER, lParam);
            const auto& p = d->profile;
            SetWindowTextW(dlg, d->isNew ? L"Add a bucket" : (L"Edit " + Utf8ToWide(p.name)).c_str());
            SetText(dlg, IDC_NAME, p.name);
            SetText(dlg, IDC_ENDPOINT, p.endpoint);
            SetText(dlg, IDC_REGION, p.region);
            SetText(dlg, IDC_BUCKET, p.bucket);
            CheckDlgButton(dlg, IDC_PATHSTYLE, p.pathStyle ? BST_CHECKED : BST_UNCHECKED);
            SetDlgItemInt(dlg, IDC_TRASHDAYS, static_cast<UINT>(p.trashRetentionDays), FALSE);
            if (!d->isNew) {
                // The name is the folder and the bucket is the content: changing either would be
                // a different profile, so they are fixed here (remove and add instead).
                SendDlgItemMessageW(dlg, IDC_NAME, EM_SETREADONLY, TRUE, 0);
                SendDlgItemMessageW(dlg, IDC_BUCKET, EM_SETREADONLY, TRUE, 0);
                SetText(dlg, IDC_KEYHINT, "Leave both key fields empty to keep the stored keys.");
            }
            SetFocus(GetDlgItem(dlg, d->isNew ? IDC_NAME : IDC_ENDPOINT));
            return FALSE;
        }
        case WM_COMMAND:
            switch (LOWORD(wParam)) {
                case IDC_TEST: {
                    auto typed = ReadForm(dlg, *d);
                    static_cast<void>(Test(dlg, *d, typed));
                    return TRUE;
                }
                case IDOK:
                    if (Save(dlg, *d)) EndDialog(dlg, IDOK);
                    return TRUE;
                case IDCANCEL:
                    EndDialog(dlg, IDCANCEL);
                    return TRUE;
            }
            break;
    }
    return FALSE;
}

// ---------------------------------------------------------------------------------------------
// Settings window (modeless)

struct SettingsWindow {
    TrayApp* app;
};

const config::Profile* Selected(HWND dlg, TrayApp& app) {
    const LRESULT i = SendDlgItemMessageW(dlg, IDC_PROFILES, LB_GETCURSEL, 0, 0);
    if (i == LB_ERR || static_cast<size_t>(i) >= app.Config().profiles.size()) return nullptr;
    return &app.Config().profiles[static_cast<size_t>(i)];
}

void RefreshList(HWND dlg, TrayApp& app) {
    const LRESULT selected = SendDlgItemMessageW(dlg, IDC_PROFILES, LB_GETCURSEL, 0, 0);
    const auto states = app.States();
    SendDlgItemMessageW(dlg, IDC_PROFILES, WM_SETREDRAW, FALSE, 0);
    SendDlgItemMessageW(dlg, IDC_PROFILES, LB_RESETCONTENT, 0, 0);
    for (const auto& p : app.Config().profiles) {
        auto it = std::find_if(states.begin(), states.end(), [&](const MountState& s) { return s.profile.id == p.id; });
        std::wstring state = L"starting";
        if (it != states.end()) {
            if (!it->mounted) {
                state = L"not running";
            } else if (it->status.offline) {
                state = L"offline";
            } else if (it->status.pendingOperations) {
                state = L"syncing " + std::to_wstring(it->status.pendingOperations);
            } else {
                state = L"up to date";
            }
        }
        const std::wstring line = Utf8ToWide(p.name) + L"  \x2014  " + Utf8ToWide(p.IsDemo() ? "demo" : p.bucket) +
                                  L"  (" + state + L")";
        SendDlgItemMessageW(dlg, IDC_PROFILES, LB_ADDSTRING, 0, reinterpret_cast<LPARAM>(line.c_str()));
    }
    SendDlgItemMessageW(dlg, IDC_PROFILES, LB_SETCURSEL, selected == LB_ERR ? 0 : selected, 0);
    SendDlgItemMessageW(dlg, IDC_PROFILES, WM_SETREDRAW, TRUE, 0);
    InvalidateRect(GetDlgItem(dlg, IDC_PROFILES), nullptr, TRUE);

    // Details of the selection: where it is and, if it failed, why.
    std::wstring status;
    if (const auto* p = Selected(dlg, app)) {
        status = L"Folder: " + MountManager::LocalPathFor(*p);
        auto it = std::find_if(states.begin(), states.end(), [&](const MountState& s) { return s.profile.id == p->id; });
        if (it != states.end() && !it->mounted) {
            status += L"\nProblem: " + Utf8ToWide(it->error);
        } else if (it != states.end() && !it->status.lastError.empty()) {
            status += L"\nLast error: " + Utf8ToWide(it->status.lastError);
        }
    } else {
        status = L"Add a profile to show a bucket as a folder.";
    }
    SetDlgItemTextW(dlg, IDC_STATUS, status.c_str());
    const BOOL has = Selected(dlg, app) != nullptr;
    EnableWindow(GetDlgItem(dlg, IDC_EDIT), has);
    EnableWindow(GetDlgItem(dlg, IDC_REMOVE), has);
    EnableWindow(GetDlgItem(dlg, IDC_OPENFOLDER), has);
}

void EditProfile(HWND dlg, TrayApp& app, const config::Profile* existing) {
    ProfileDialog d{&app, existing == nullptr, existing ? *existing : config::Profile{}};
    if (!existing) d.profile.region.clear();
    if (DialogBoxParamW(app.Instance(), MAKEINTRESOURCEW(IDD_PROFILE), dlg, ProfileProc,
                        reinterpret_cast<LPARAM>(&d)) == IDOK) {
        RefreshList(dlg, app);
    }
}

INT_PTR CALLBACK SettingsProc(HWND dlg, UINT msg, WPARAM wParam, LPARAM lParam) {
    auto* w = reinterpret_cast<SettingsWindow*>(GetWindowLongPtrW(dlg, DWLP_USER));
    switch (msg) {
        case WM_INITDIALOG: {
            w = reinterpret_cast<SettingsWindow*>(lParam);
            SetWindowLongPtrW(dlg, DWLP_USER, lParam);
            HICON icon = LoadIconW(w->app->Instance(), MAKEINTRESOURCEW(IDI_APP));
            SendMessageW(dlg, WM_SETICON, ICON_BIG, reinterpret_cast<LPARAM>(icon));
            SendMessageW(dlg, WM_SETICON, ICON_SMALL, reinterpret_cast<LPARAM>(icon));
            CheckDlgButton(dlg, IDC_AUTOSTART, IsAutostartEnabled() ? BST_CHECKED : BST_UNCHECKED);
            RefreshList(dlg, *w->app);
            SetTimer(dlg, kRefreshTimer, 1500, nullptr);
            return TRUE;
        }
        case WM_TIMER:
            RefreshList(dlg, *w->app);
            return TRUE;
        case WM_COMMAND: {
            TrayApp& app = *w->app;
            switch (LOWORD(wParam)) {
                case IDC_PROFILES:
                    if (HIWORD(wParam) == LBN_SELCHANGE) RefreshList(dlg, app);
                    if (HIWORD(wParam) == LBN_DBLCLK) EditProfile(dlg, app, Selected(dlg, app));
                    return TRUE;
                case IDC_ADD:
                    EditProfile(dlg, app, nullptr);
                    return TRUE;
                case IDC_EDIT:
                    if (const auto* p = Selected(dlg, app)) EditProfile(dlg, app, p);
                    return TRUE;
                case IDC_OPENFOLDER:
                    if (const auto* p = Selected(dlg, app)) app.OpenFolder(*p);
                    return TRUE;
                case IDC_REMOVE:
                    if (const auto* p = Selected(dlg, app)) {
                        const std::wstring question =
                            L"Remove the profile \"" + Utf8ToWide(p->name) +
                            L"\"?\n\nIts folder is removed from Explorer and its keys are deleted from Credential "
                            L"Manager. Nothing is deleted from the bucket. The local folder stays; files that were "
                            L"not downloaded will no longer open.";
                        if (MessageBoxW(dlg, question.c_str(), L"Bucketfold", MB_ICONQUESTION | MB_YESNO | MB_DEFBUTTON2) ==
                            IDYES) {
                            if (auto st = app.RemoveProfile(p->id); !st) ShowError(dlg, st.error().message);
                            RefreshList(dlg, app);
                        }
                    }
                    return TRUE;
                case IDC_AUTOSTART:
                    if (auto st = SetAutostart(IsDlgButtonChecked(dlg, IDC_AUTOSTART) == BST_CHECKED); !st) {
                        ShowError(dlg, st.error().message);
                    }
                    return TRUE;
                case IDC_OPENLOG:
                    app.OpenLog();
                    return TRUE;
                case IDOK:
                case IDCANCEL:
                    DestroyWindow(dlg);
                    return TRUE;
            }
            break;
        }
        case WM_DESTROY:
            KillTimer(dlg, kRefreshTimer);
            w->app->SettingsClosed();
            delete w;
            return TRUE;
    }
    return FALSE;
}

}  // namespace

HWND CreateSettingsWindow(TrayApp& app, HWND owner) {
    (void)owner;  // no owner: the settings window gets its own taskbar button
    return CreateDialogParamW(app.Instance(), MAKEINTRESOURCEW(IDD_SETTINGS), nullptr, SettingsProc,
                              reinterpret_cast<LPARAM>(new SettingsWindow{&app}));
}

}  // namespace bf::tray
