#pragma once

#include <windows.h>

#include <shellapi.h>

#include <condition_variable>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <vector>

#include "common/result.h"
#include "config/config.h"
#include "config/credentials.h"
#include "core/mount_manager.h"

namespace bf::tray {

// Runs tasks one at a time on a thread in the multi-threaded COM apartment. Mounting registers
// sync roots through WinRT, whose blocking .get() is not allowed on the UI (STA) thread.
class MtaWorker {
public:
    MtaWorker();
    ~MtaWorker();
    void Post(std::function<void()> task);

private:
    std::thread thread_;
    std::mutex mutex_;
    std::condition_variable cv_;
    std::deque<std::function<void()>> tasks_;
    bool stop_ = false;
};

enum class TrayIcon { Normal = 0, Sync = 1, Paused = 2, Error = 3 };

struct Summary {
    TrayIcon icon = TrayIcon::Normal;
    std::wstring text;
};
Summary Summarize(const std::vector<MountState>& states, bool paused, bool anyProfiles);

bool IsAutostartEnabled();
Status SetAutostart(bool enabled);

class TrayApp {
public:
    explicit TrayApp(HINSTANCE instance);
    ~TrayApp();
    int Run();

    // --- used by the settings dialogs (UI thread)
    const config::AppConfig& Config() const { return config_; }
    std::vector<MountState> States() { return manager_->States(); }
    Status AddProfile(const config::Profile& profile, const std::optional<config::S3Keys>& keys);
    Status UpdateProfile(const config::Profile& profile, const std::optional<config::S3Keys>& keys);
    Status RemoveProfile(const std::string& profileId);
    void OpenFolder(const config::Profile& profile);
    void OpenLog();
    HINSTANCE Instance() const { return instance_; }
    void SettingsClosed() { settings_ = nullptr; }

private:
    static LRESULT CALLBACK WndProc(HWND, UINT, WPARAM, LPARAM);
    LRESULT HandleMessage(UINT msg, WPARAM wParam, LPARAM lParam);
    void AddTrayIcon();
    void UpdateTrayIcon(bool force);
    void ShowMenu(POINT at);
    void ShowSettings();
    void Balloon(const std::wstring& title, const std::wstring& text);
    Status SaveConfig();
    void Exit();

    HINSTANCE instance_;
    HWND hwnd_ = nullptr;
    HWND settings_ = nullptr;
    UINT taskbarCreated_ = 0;
    HICON icons_[4] = {};
    TrayIcon currentIcon_ = TrayIcon::Normal;
    std::wstring currentTip_;
    bool iconAdded_ = false;
    bool exiting_ = false;

    std::wstring configPath_;
    config::AppConfig config_;
    std::unique_ptr<MountManager> manager_;
    MtaWorker worker_;
};

// settings_dialog.cpp
HWND CreateSettingsWindow(TrayApp& app, HWND owner);

}  // namespace bf::tray
