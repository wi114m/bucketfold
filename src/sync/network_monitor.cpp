#include <winsock2.h>
#include <ws2ipdef.h>
#include <windows.h>
#include <iphlpapi.h>
#include <netioapi.h>

#include "sync/network_monitor.h"

#include "common/log.h"

#pragma comment(lib, "iphlpapi.lib")

namespace bf::sync {

NetworkMonitor::NetworkMonitor(std::function<void()> onChange) : onChange_(std::move(onChange)) {
    HANDLE handle = nullptr;
    const DWORD rc = NotifyIpInterfaceChange(
        AF_UNSPEC,
        [](PVOID context, PMIB_IPINTERFACE_ROW, MIB_NOTIFICATION_TYPE) {
            static_cast<NetworkMonitor*>(context)->onChange_();
        },
        this, FALSE, &handle);
    if (rc != NO_ERROR) {
        LogWarn("network change notifications unavailable (" + std::to_string(rc) + "); retries rely on backoff only");
        return;
    }
    handle_ = handle;
}

NetworkMonitor::~NetworkMonitor() {
    // Waits for running callbacks to finish, so onChange_ is not used after this returns.
    if (handle_) CancelMibChangeNotify2(handle_);
}

}  // namespace bf::sync
