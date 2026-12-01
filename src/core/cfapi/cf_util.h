#pragma once

// Small helpers shared by the Cloud Files code. Include after "core/cfapi/cfapi_include.h".

#include <cstdio>
#include <optional>
#include <string>
#include <string_view>

#include <vector>

#include "common/datetime.h"
#include "core/cfapi/placeholder_identity.h"

namespace bf::cfapi {

// Our FileIdentity blob of an open placeholder, if it has one.
inline std::optional<PlaceholderIdentity> ReadIdentity(HANDLE h) {
    std::vector<BYTE> buffer(sizeof(CF_PLACEHOLDER_BASIC_INFO) + kMaxIdentitySize);
    DWORD returned = 0;
    if (FAILED(CfGetPlaceholderInfo(h, CF_PLACEHOLDER_INFO_BASIC, buffer.data(), static_cast<DWORD>(buffer.size()),
                                    &returned))) {
        return std::nullopt;
    }
    const auto* info = reinterpret_cast<const CF_PLACEHOLDER_BASIC_INFO*>(buffer.data());
    return DecodeIdentity(info->FileIdentity, info->FileIdentityLength);
}

inline std::string Hex(HRESULT hr) {
    char buf[16];
    std::snprintf(buf, sizeof buf, "0x%08lX", static_cast<unsigned long>(hr));
    return buf;
}

inline LARGE_INTEGER Li(int64_t v) {
    LARGE_INTEGER li;
    li.QuadPart = v;
    return li;
}

inline LARGE_INTEGER ToFileTime(TimePoint tp) {
    // FILETIME: 100 ns ticks since 1601-01-01. system_clock: since 1970-01-01.
    if (tp == TimePoint{}) tp = std::chrono::system_clock::now();
    using Ticks = std::chrono::duration<int64_t, std::ratio<1, 10'000'000>>;
    return Li(std::chrono::duration_cast<Ticks>(tp.time_since_epoch()).count() + 116'444'736'000'000'000LL);
}

// Placeholder state of a path without opening it (FindFirstFile does not hydrate or populate).
// nullopt if the path does not exist.
struct PathState {
    DWORD attributes = 0;
    CF_PLACEHOLDER_STATE state = CF_PLACEHOLDER_STATE_NO_STATES;
    bool IsDirectory() const { return attributes & FILE_ATTRIBUTE_DIRECTORY; }
    bool IsPlaceholder() const { return state & CF_PLACEHOLDER_STATE_PLACEHOLDER; }
    bool IsInSync() const { return state & CF_PLACEHOLDER_STATE_IN_SYNC; }
    // Directories: not yet populated. Files: not (fully) hydrated.
    bool IsPartial() const { return state & CF_PLACEHOLDER_STATE_PARTIAL; }
    // Files: at least some data is on disk (fully or partly hydrated).
    bool HasLocalData() const { return !IsPartial() || (state & CF_PLACEHOLDER_STATE_PARTIALLY_ON_DISK); }
};

// "Always keep on this device" / "Free up space" in Explorer only set these attributes; acting on
// them (download / free the space) is the provider's job.
inline bool IsPinned(DWORD attributes) { return attributes & FILE_ATTRIBUTE_PINNED; }
inline bool IsUnpinned(DWORD attributes) { return attributes & FILE_ATTRIBUTE_UNPINNED; }

// Downloads a whole placeholder now. Blocks until done; the data arrives through our own
// FETCH_DATA callback, so never call this on a callback/hydration thread.
inline HRESULT HydrateFile(const std::wstring& path) {
    HANDLE h = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                           OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return HRESULT_FROM_WIN32(GetLastError());
    LARGE_INTEGER zero{}, eof{};
    eof.QuadPart = CF_EOF;
    const HRESULT hr = CfHydratePlaceholder(h, zero, eof, CF_HYDRATE_FLAG_NONE, nullptr);
    CloseHandle(h);
    return hr;
}

// Frees the local copy of an in-sync placeholder ("Free up space"), then clears the UNPINNED
// request: it was a one-time action, and leaving it set would make us throw the data away again
// every time the user opens the file.
//
// The handle is opened with no sharing: with a shared handle CfDehydratePlaceholder was seen to
// block indefinitely (stage 3), while dehydrating through an exclusive handle returns at once.
// If another program has the file open, this fails with a sharing violation and is retried.
inline HRESULT DehydrateAndUnpin(const std::wstring& path) {
    HANDLE h = CreateFileW(path.c_str(), FILE_READ_ATTRIBUTES | FILE_WRITE_ATTRIBUTES, 0, nullptr, OPEN_EXISTING,
                           FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
    if (h == INVALID_HANDLE_VALUE) return HRESULT_FROM_WIN32(GetLastError());
    LARGE_INTEGER zero{}, eof{};
    eof.QuadPart = CF_EOF;
    HRESULT hr = CfDehydratePlaceholder(h, zero, eof, CF_DEHYDRATE_FLAG_NONE, nullptr);
    if (SUCCEEDED(hr)) hr = CfSetPinState(h, CF_PIN_STATE_UNSPECIFIED, CF_SET_PIN_FLAG_NONE, nullptr);
    CloseHandle(h);
    return hr;
}

inline std::optional<PathState> GetPathState(const std::wstring& path) {
    WIN32_FIND_DATAW fd;
    HANDLE find = FindFirstFileExW(path.c_str(), FindExInfoBasic, &fd, FindExSearchNameMatch, nullptr, 0);
    if (find == INVALID_HANDLE_VALUE) return std::nullopt;
    FindClose(find);
    return PathState{fd.dwFileAttributes, CfGetPlaceholderStateFromFindData(&fd)};
}

}  // namespace bf::cfapi
