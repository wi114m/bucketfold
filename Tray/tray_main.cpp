// Bucketfold tray app: runs every profile in the background, shows the sync state in the
// notification area, and offers settings. The command-line tool (bucketfold.exe) is separate.

#include "tray_app.h"

#include <commctrl.h>
#include <objbase.h>
#include <windowsx.h>

#include <algorithm>

#include "common/log.h"
#include "common/strings.h"
#include "common/version.h"
#include "core/storage_factory.h"
#include "resource.h"

#pragma comment(lib, "comctl32.lib")
#pragma comment(lib, "shell32.lib")
#pragma comment(lib, "ole32.lib")

namespace bf::tray {
namespace {

constexpr wchar_t kWindowClass[] = L"BucketfoldTrayWindow";
constexpr wchar_t kInstanceMutex[] = L"Local\\Bucketfold.Tray";
constexpr wchar_t kRunKey[] = L"Software\\Microsoft\\Windows\\CurrentVersion\\Run";
constexpr wchar_t kRunValue[] = L"Bucketfold";
constexpr UINT kTrayId = 1;
constexpr UINT WM_APP_TRAY = WM_APP + 1;      // notification-area callback
constexpr UINT WM_APP_SETTINGS = WM_APP + 2;  // a second instance asks us to show settings
constexpr UINT WM_APP_MOUNTED = WM_APP + 3;   // initial mount finished (worker thread)
constexpr UINT WM_APP_QUIT = WM_APP + 4;      // unmount finished (worker thread)
constexpr UINT_PTR kStatusTimer = 1;

enum MenuId : UINT {
    ID_OPEN_BASE = 1000,  // + profile index
    ID_SYNC_NOW = 2001,
    ID_PAUSE,
    ID_SETTINGS,
    ID_LOG,
    ID_EXIT,
};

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

std::wstring Plural(size_t n, const wchar_t* one, const wchar_t* many) {
    return std::to_wstring(n) + L" " + (n == 1 ? one : many);
}

}  // namespace

// --------------------------------------------------------------------------------------------

MtaWorker::MtaWorker() {
    thread_ = std::thread([this] {
        CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        for (;;) {
            std::function<void()> task;
            {
                std::unique_lock lock(mutex_);
                cv_.wait(lock, [this] { return stop_ || !tasks_.empty(); });
                if (tasks_.empty()) break;  // stop requested and everything done
                task = std::move(tasks_.front());
                tasks_.pop_front();
            }
            task();
        }
        CoUninitialize();
    });
}

MtaWorker::~MtaWorker() {
    {
        std::lock_guard lock(mutex_);
        stop_ = true;
    }
    cv_.notify_all();
    thread_.join();
}

void MtaWorker::Post(std::function<void()> task) {
    {
        std::lock_guard lock(mutex_);
        tasks_.push_back(std::move(task));
    }
    cv_.notify_all();
}

// --------------------------------------------------------------------------------------------

Summary Summarize(const std::vector<MountState>& states, bool paused, bool anyProfiles) {
    if (!anyProfiles) return {TrayIcon::Normal, L"No profiles yet. Open Settings to add a bucket."};
    size_t notMounted = 0, pending = 0, failedOps = 0;
    bool offline = false;
    for (const auto& s : states) {
        if (!s.mounted) ++notMounted;
        pending += s.status.pendingOperations;
        failedOps += s.status.failedOperations;
        offline = offline || s.status.offline;
    }
    if (paused) return {TrayIcon::Paused, L"Paused" + (pending ? L" (" + Plural(pending, L"change", L"changes") + L" waiting)" : L"")};
    if (notMounted) return {TrayIcon::Error, Plural(notMounted, L"profile", L"profiles") + L" could not start (see Settings)"};
    if (offline) return {TrayIcon::Error, L"Offline: " + Plural(pending, L"change", L"changes") + L" waiting"};
    if (failedOps) return {TrayIcon::Error, Plural(failedOps, L"change", L"changes") + L" could not be synced (see the log)"};
    if (pending) return {TrayIcon::Sync, L"Syncing " + Plural(pending, L"change", L"changes")};
    return {TrayIcon::Normal, L"Up to date"};
}

bool IsAutostartEnabled() {
    wchar_t value[MAX_PATH * 2];
    DWORD size = sizeof value;
    return RegGetValueW(HKEY_CURRENT_USER, kRunKey, kRunValue, RRF_RT_REG_SZ, nullptr, value, &size) == ERROR_SUCCESS;
}

Status SetAutostart(bool enabled) {
    HKEY key = nullptr;
    LSTATUS rc = RegCreateKeyExW(HKEY_CURRENT_USER, kRunKey, 0, nullptr, 0, KEY_SET_VALUE, nullptr, &key, nullptr);
    if (rc == ERROR_SUCCESS) {
        if (enabled) {
            const std::wstring command = L"\"" + ExePath() + L"\"";
            rc = RegSetValueExW(key, kRunValue, 0, REG_SZ, reinterpret_cast<const BYTE*>(command.c_str()),
                                static_cast<DWORD>((command.size() + 1) * sizeof(wchar_t)));
        } else {
            rc = RegDeleteValueW(key, kRunValue);
            if (rc == ERROR_FILE_NOT_FOUND) rc = ERROR_SUCCESS;
        }
        RegCloseKey(key);
    }
    if (rc != ERROR_SUCCESS) return Error{ErrorKind::Internal, "cannot change autostart: " + Win32Message(rc)};
    return {};
}

// --------------------------------------------------------------------------------------------

TrayApp::TrayApp(HINSTANCE instance) : instance_(instance), manager_(std::make_unique<MountManager>(CreateStorage)) {
    const int ids[] = {IDI_TRAY_NORMAL, IDI_TRAY_SYNC, IDI_TRAY_PAUSED, IDI_TRAY_ERROR};
    for (int i = 0; i < 4; ++i) {
        // LoadIconMetric picks the frame for the current DPI (LIM_SMALL = notification area size).
        LoadIconMetric(instance_, MAKEINTRESOURCEW(ids[i]), LIM_SMALL, &icons_[i]);
    }
}

TrayApp::~TrayApp() {
    for (HICON icon : icons_) {
        if (icon) DestroyIcon(icon);
    }
}

Status TrayApp::SaveConfig() {
    return config::SaveConfig(configPath_, config_);
}

int TrayApp::Run() {
    configPath_ = config::DefaultConfigPath();
    auto loaded = config::LoadConfig(configPath_);
    if (!loaded) {
        MessageBoxW(nullptr, Utf8ToWide("Cannot read the settings:\n" + loaded.error().ToString()).c_str(), L"Bucketfold",
                    MB_ICONERROR);
        return 1;
    }
    config_ = std::move(*loaded);

    WNDCLASSEXW wc{sizeof wc};
    wc.lpfnWndProc = WndProc;
    wc.hInstance = instance_;
    wc.lpszClassName = kWindowClass;
    RegisterClassExW(&wc);
    // A hidden top-level window (not message-only: those do not receive TaskbarCreated).
    hwnd_ = CreateWindowExW(0, kWindowClass, L"Bucketfold", WS_OVERLAPPED, 0, 0, 0, 0, nullptr, nullptr, instance_, this);
    taskbarCreated_ = RegisterWindowMessageW(L"TaskbarCreated");
    AddTrayIcon();
    SetTimer(hwnd_, kStatusTimer, 2000, nullptr);

    worker_.Post([this] {
        manager_->MountAll(config_);
        PostMessageW(hwnd_, WM_APP_MOUNTED, 0, 0);
    });
    if (config_.profiles.empty()) ShowSettings();

    MSG msg;
    while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
        if (settings_ && IsDialogMessageW(settings_, &msg)) continue;  // Tab/Enter in the settings window
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
    return 0;
}

LRESULT CALLBACK TrayApp::WndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    if (msg == WM_NCCREATE) {
        auto* app = static_cast<TrayApp*>(reinterpret_cast<CREATESTRUCTW*>(lParam)->lpCreateParams);
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(app));
        app->hwnd_ = hwnd;
    }
    auto* app = reinterpret_cast<TrayApp*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    return app ? app->HandleMessage(msg, wParam, lParam) : DefWindowProcW(hwnd, msg, wParam, lParam);
}

void TrayApp::AddTrayIcon() {
    NOTIFYICONDATAW nid{sizeof nid};
    nid.hWnd = hwnd_;
    nid.uID = kTrayId;
    nid.uFlags = NIF_ICON | NIF_TIP | NIF_MESSAGE | NIF_SHOWTIP;
    nid.uCallbackMessage = WM_APP_TRAY;
    nid.hIcon = icons_[static_cast<int>(currentIcon_)];
    wcscpy_s(nid.szTip, L"Bucketfold");
    iconAdded_ = Shell_NotifyIconW(NIM_ADD, &nid);
    nid.uVersion = NOTIFYICON_VERSION_4;  // richer callbacks: WM_CONTEXTMENU, NIN_SELECT, anchor point
    Shell_NotifyIconW(NIM_SETVERSION, &nid);
    UpdateTrayIcon(true);
}

void TrayApp::UpdateTrayIcon(bool force) {
    const Summary s = Summarize(manager_->States(), manager_->IsPaused(), !config_.profiles.empty());
    std::wstring tip = L"Bucketfold: " + s.text;
    if (tip.size() > 127) tip.resize(127);
    if (!force && s.icon == currentIcon_ && tip == currentTip_) return;
    currentIcon_ = s.icon;
    currentTip_ = tip;
    NOTIFYICONDATAW nid{sizeof nid};
    nid.hWnd = hwnd_;
    nid.uID = kTrayId;
    nid.uFlags = NIF_ICON | NIF_TIP | NIF_SHOWTIP;
    nid.hIcon = icons_[static_cast<int>(s.icon)];
    wcscpy_s(nid.szTip, tip.c_str());
    Shell_NotifyIconW(NIM_MODIFY, &nid);
}

void TrayApp::Balloon(const std::wstring& title, const std::wstring& text) {
    NOTIFYICONDATAW nid{sizeof nid};
    nid.hWnd = hwnd_;
    nid.uID = kTrayId;
    nid.uFlags = NIF_INFO;
    nid.dwInfoFlags = NIIF_WARNING;
    wcsncpy_s(nid.szInfoTitle, title.c_str(), _TRUNCATE);
    wcsncpy_s(nid.szInfo, text.c_str(), _TRUNCATE);
    Shell_NotifyIconW(NIM_MODIFY, &nid);
}

void TrayApp::ShowMenu(POINT at) {
    HMENU menu = CreatePopupMenu();
    const Summary s = Summarize(manager_->States(), manager_->IsPaused(), !config_.profiles.empty());
    AppendMenuW(menu, MF_STRING | MF_GRAYED, 0, (L"Bucketfold: " + s.text).c_str());
    AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);

    const auto states = manager_->States();
    for (size_t i = 0; i < config_.profiles.size(); ++i) {
        const auto& p = config_.profiles[i];
        std::wstring label = L"Open " + Utf8ToWide(p.name);
        auto it = std::find_if(states.begin(), states.end(), [&](const MountState& m) { return m.profile.id == p.id; });
        if (it != states.end() && !it->mounted) label += L"  (not running)";
        AppendMenuW(menu, MF_STRING, ID_OPEN_BASE + i, label.c_str());
    }
    if (!config_.profiles.empty()) AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(menu, MF_STRING, ID_SYNC_NOW, L"Sync &now");
    AppendMenuW(menu, MF_STRING | (manager_->IsPaused() ? MF_CHECKED : MF_UNCHECKED), ID_PAUSE, L"&Pause syncing");
    AppendMenuW(menu, MF_STRING, ID_SETTINGS, L"&Settings...");
    AppendMenuW(menu, MF_STRING, ID_LOG, L"Open &log");
    AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(menu, MF_STRING, ID_EXIT, L"E&xit");
    SetMenuDefaultItem(menu, config_.profiles.empty() ? ID_SETTINGS : ID_OPEN_BASE, FALSE);

    // Without SetForegroundWindow the menu does not close when the user clicks elsewhere, and
    // without the WM_NULL afterwards it can need a second click (documented TrackPopupMenu quirk).
    SetForegroundWindow(hwnd_);
    const UINT cmd = TrackPopupMenuEx(menu, TPM_RETURNCMD | TPM_RIGHTBUTTON | TPM_BOTTOMALIGN, at.x, at.y, hwnd_, nullptr);
    PostMessageW(hwnd_, WM_NULL, 0, 0);
    DestroyMenu(menu);

    if (cmd >= ID_OPEN_BASE && cmd < ID_OPEN_BASE + config_.profiles.size()) {
        OpenFolder(config_.profiles[cmd - ID_OPEN_BASE]);
    } else if (cmd == ID_SYNC_NOW) {
        manager_->RetryNow();
    } else if (cmd == ID_PAUSE) {
        manager_->SetPaused(!manager_->IsPaused());
        UpdateTrayIcon(true);
    } else if (cmd == ID_SETTINGS) {
        ShowSettings();
    } else if (cmd == ID_LOG) {
        OpenLog();
    } else if (cmd == ID_EXIT) {
        Exit();
    }
}

void TrayApp::ShowSettings() {
    if (!settings_) settings_ = CreateSettingsWindow(*this, hwnd_);
    if (settings_) {
        ShowWindow(settings_, SW_SHOW);
        SetForegroundWindow(settings_);
    }
}

void TrayApp::OpenFolder(const config::Profile& profile) {
    ShellExecuteW(nullptr, L"open", MountManager::LocalPathFor(profile).c_str(), nullptr, nullptr, SW_SHOWNORMAL);
}

void TrayApp::OpenLog() {
    const std::wstring log = MountManager::DataDirectory() + L"\\logs\\bucketfold.log";
    ShellExecuteW(nullptr, L"open", log.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
}

Status TrayApp::AddProfile(const config::Profile& profile, const std::optional<config::S3Keys>& keys) {
    if (keys) {
        if (auto st = config::SaveKeys(profile.id, *keys); !st) return st;
    }
    config_.profiles.push_back(profile);
    if (auto st = SaveConfig(); !st) {
        config_.profiles.pop_back();
        static_cast<void>(config::DeleteKeys(profile.id));
        return st;
    }
    worker_.Post([this, profile] { static_cast<void>(manager_->Mount(profile)); });
    UpdateTrayIcon(true);
    return {};
}

Status TrayApp::UpdateProfile(const config::Profile& profile, const std::optional<config::S3Keys>& keys) {
    auto it = std::find_if(config_.profiles.begin(), config_.profiles.end(),
                           [&](const config::Profile& p) { return p.id == profile.id; });
    if (it == config_.profiles.end()) return Error{ErrorKind::NotFound, "profile not found"};
    if (keys) {
        if (auto st = config::SaveKeys(profile.id, *keys); !st) return st;
    }
    const config::Profile previous = *it;
    *it = profile;
    if (auto st = SaveConfig(); !st) {
        *it = previous;
        return st;
    }
    // Endpoint, keys or options changed: reconnect with the new settings. Queued changes stay in
    // the profile's state database and are sent by the new connection.
    worker_.Post([this, profile] {
        manager_->Unmount(profile.id);
        if (profile.enabled) static_cast<void>(manager_->Mount(profile));
    });
    return {};
}

Status TrayApp::RemoveProfile(const std::string& profileId) {
    auto it = std::find_if(config_.profiles.begin(), config_.profiles.end(),
                           [&](const config::Profile& p) { return p.id == profileId; });
    if (it == config_.profiles.end()) return Error{ErrorKind::NotFound, "profile not found"};
    const config::Profile profile = *it;
    config_.profiles.erase(it);
    if (auto st = SaveConfig(); !st) return st;
    static_cast<void>(config::DeleteKeys(profile.id));
    worker_.Post([this, profile] {
        manager_->Unmount(profile.id);
        LogIfFailed(MountManager::Forget(profile), "remove profile");
    });
    UpdateTrayIcon(true);
    return {};
}

void TrayApp::Exit() {
    if (exiting_) return;
    exiting_ = true;
    if (settings_) DestroyWindow(settings_);
    KillTimer(hwnd_, kStatusTimer);
    NOTIFYICONDATAW nid{sizeof nid};
    nid.hWnd = hwnd_;
    nid.uID = kTrayId;
    Shell_NotifyIconW(NIM_DELETE, &nid);
    // Disconnect cleanly (finishes running operations; queued ones stay for next time).
    worker_.Post([this] {
        manager_->UnmountAll();
        PostMessageW(hwnd_, WM_APP_QUIT, 0, 0);
    });
}

LRESULT TrayApp::HandleMessage(UINT msg, WPARAM wParam, LPARAM lParam) {
    if (msg == taskbarCreated_ && taskbarCreated_) {  // Explorer restarted: the icon is gone
        AddTrayIcon();
        return 0;
    }
    switch (msg) {
        case WM_APP_TRAY:
            switch (LOWORD(lParam)) {
                case WM_CONTEXTMENU:
                case NIN_SELECT:
                case NIN_KEYSELECT:
                    // NOTIFYICON_VERSION_4: the anchor point of the icon comes in wParam.
                    ShowMenu({GET_X_LPARAM(wParam), GET_Y_LPARAM(wParam)});
                    return 0;
                case WM_LBUTTONDBLCLK:
                    if (!config_.profiles.empty()) {
                        OpenFolder(config_.profiles.front());
                    } else {
                        ShowSettings();
                    }
                    return 0;
            }
            return 0;
        case WM_APP_SETTINGS:
            ShowSettings();
            return 0;
        case WM_APP_MOUNTED: {
            std::wstring failed;
            for (const auto& s : manager_->States()) {
                if (!s.mounted) failed += Utf8ToWide(s.profile.name) + L": " + Utf8ToWide(s.error) + L"\n";
            }
            if (!failed.empty()) Balloon(L"Some folders could not start", failed);
            UpdateTrayIcon(true);
            return 0;
        }
        case WM_TIMER:
            UpdateTrayIcon(false);
            return 0;
        case WM_CLOSE:  // e.g. an installer asking us to quit: same clean shutdown as "Exit"
            Exit();
            return 0;
        case WM_APP_QUIT:
            DestroyWindow(hwnd_);
            return 0;
        case WM_QUERYENDSESSION:
            return TRUE;
        case WM_ENDSESSION:
            // Logging off: there is no time for the worker; disconnect synchronously.
            if (wParam) manager_->UnmountAll();
            return 0;
        case WM_DESTROY:
            PostQuitMessage(0);
            return 0;
    }
    return DefWindowProcW(hwnd_, msg, wParam, lParam);
}

}  // namespace bf::tray

int WINAPI wWinMain(HINSTANCE instance, HINSTANCE, PWSTR, int) {
    using namespace bf;
    // Second start (e.g. from the Start menu while running): show the running instance's settings.
    HANDLE mutex = CreateMutexW(nullptr, TRUE, bf::tray::kInstanceMutex);
    if (GetLastError() == ERROR_ALREADY_EXISTS) {
        if (HWND existing = FindWindowW(bf::tray::kWindowClass, nullptr)) PostMessageW(existing, bf::tray::WM_APP_SETTINGS, 0, 0);
        return 0;
    }
    CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);  // UI thread: STA (shell APIs, dialogs)
    INITCOMMONCONTROLSEX icc{sizeof icc, ICC_STANDARD_CLASSES};
    InitCommonControlsEx(&icc);

    SetLogToStderr(false);
    SetLogFile(MountManager::DataDirectory() + L"\\logs\\bucketfold.log");
    LogInfo("Bucketfold tray " + std::string(kVersion) + " starting");

    int rc;
    {
        bf::tray::TrayApp app(instance);
        rc = app.Run();
    }
    LogInfo("Bucketfold tray stopped");
    CoUninitialize();
    ReleaseMutex(mutex);
    CloseHandle(mutex);
    return rc;
}
