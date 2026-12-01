#pragma once

// Small helpers shared by the Cloud Files code. Include after "core/cfapi/cfapi_include.h".

#include <cstdio>
#include <optional>
#include <string>
#include <string_view>

#include "common/datetime.h"

namespace bf::cfapi {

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

inline std::optional<PathState> GetPathState(const std::wstring& path) {
    WIN32_FIND_DATAW fd;
    HANDLE find = FindFirstFileExW(path.c_str(), FindExInfoBasic, &fd, FindExSearchNameMatch, nullptr, 0);
    if (find == INVALID_HANDLE_VALUE) return std::nullopt;
    FindClose(find);
    return PathState{fd.dwFileAttributes, CfGetPlaceholderStateFromFindData(&fd)};
}

}  // namespace bf::cfapi
