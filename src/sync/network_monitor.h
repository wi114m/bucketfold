#pragma once

// Calls back when an IP interface changes (Wi-Fi reconnects, cable plugged in, VPN up), so the
// queue can retry at once instead of waiting out its backoff. Uses NotifyIpInterfaceChange,
// available on every supported Windows version (unlike the newer connectivity-hint API).

#include <functional>

namespace bf::sync {

class NetworkMonitor {
public:
    explicit NetworkMonitor(std::function<void()> onChange);
    ~NetworkMonitor();
    NetworkMonitor(const NetworkMonitor&) = delete;
    NetworkMonitor& operator=(const NetworkMonitor&) = delete;

private:
    std::function<void()> onChange_;
    void* handle_ = nullptr;
};

}  // namespace bf::sync
