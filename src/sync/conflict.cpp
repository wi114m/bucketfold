#include <windows.h>

#include "sync/conflict.h"

#include <cstdio>

namespace bf::sync {

bool RemoteChangedSince(const BaseVersion& base, const storage::ObjectInfo& remote) {
    if (!base.etag.empty() && !remote.etag.empty()) return base.etag != remote.etag;
    if (base.lastModified && remote.lastModified != TimePoint{}) return remote.lastModified > *base.lastModified;
    return true;
}

bool IsMd5Etag(std::string_view etag) {
    if (etag.size() != 32) return false;
    for (char c : etag) {
        const bool hex = (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F');
        if (!hex) return false;
    }
    return true;
}

Date LocalToday() {
    SYSTEMTIME t;
    GetLocalTime(&t);
    return {t.wYear, t.wMonth, t.wDay};
}

std::wstring MakeConflictName(std::wstring_view fileName, Date date,
                              const std::function<bool(const std::wstring&)>& exists) {
    size_t dot = fileName.find_last_of(L'.');
    if (dot == 0 || dot == std::wstring_view::npos) dot = fileName.size();  // no extension / dotfile
    const std::wstring_view stem = fileName.substr(0, dot);
    const std::wstring_view ext = fileName.substr(dot);

    wchar_t day[16];
    std::swprintf(day, std::size(day), L"%04d-%02u-%02u", date.year, date.month, date.day);
    for (int n = 1;; ++n) {
        std::wstring name = std::wstring(stem) + L" (conflict " + day + (n > 1 ? L" " + std::to_wstring(n) : L"") +
                            L")" + std::wstring(ext);
        if (!exists || !exists(name)) return name;
    }
}

}  // namespace bf::sync
