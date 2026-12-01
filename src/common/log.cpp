#include <windows.h>

#include "common/log.h"

#include <atomic>
#include <cstdio>
#include <filesystem>
#include <mutex>

namespace bf {
namespace {

std::atomic<LogLevel> g_level{LogLevel::Info};
std::atomic<bool> g_stderr{true};

struct LogFile {
    std::mutex mutex;
    std::wstring path;
    FILE* file = nullptr;
    uint64_t size = 0;
    uint64_t maxBytes = 0;
    int keep = 0;

    std::wstring Rotated(int i) const {
        const std::filesystem::path p(path);
        return (p.parent_path() / (p.stem().wstring() + L"." + std::to_wstring(i) + p.extension().wstring())).wstring();
    }

    void Rotate() {
        if (file) std::fclose(file);
        file = nullptr;
        DeleteFileW(Rotated(keep).c_str());
        for (int i = keep - 1; i >= 1; --i) MoveFileExW(Rotated(i).c_str(), Rotated(i + 1).c_str(), MOVEFILE_REPLACE_EXISTING);
        MoveFileExW(path.c_str(), Rotated(1).c_str(), MOVEFILE_REPLACE_EXISTING);
        Open();
    }

    bool Open() {
        // _SH_DENYWR: others (a text editor, tail) may read the log while we write it.
        file = _wfsopen(path.c_str(), L"ab", _SH_DENYWR);
        if (!file) return false;
        std::fseek(file, 0, SEEK_END);
        size = static_cast<uint64_t>(_ftelli64(file));
        return true;
    }
};

LogFile& File() {
    static LogFile f;
    return f;
}

std::mutex g_stderrMutex;

const char* LevelName(LogLevel level) {
    switch (level) {
        case LogLevel::Debug: return "DEBUG";
        case LogLevel::Info: return "INFO ";
        case LogLevel::Warn: return "WARN ";
        case LogLevel::Error: return "ERROR";
    }
    return "?";
}

}  // namespace

void SetLogLevel(LogLevel level) {
    g_level = level;
}

LogLevel GetLogLevel() {
    return g_level;
}

LogLevel ParseLogLevel(std::string_view name) {
    if (name == "debug") return LogLevel::Debug;
    if (name == "warn") return LogLevel::Warn;
    if (name == "error") return LogLevel::Error;
    return LogLevel::Info;
}

void SetLogToStderr(bool enabled) {
    g_stderr = enabled;
}

bool SetLogFile(const std::wstring& path, uint64_t maxBytes, int keepFiles) {
    std::error_code ec;
    std::filesystem::create_directories(std::filesystem::path(path).parent_path(), ec);
    auto& f = File();
    std::lock_guard lock(f.mutex);
    if (f.file) std::fclose(f.file);
    f.file = nullptr;
    f.path = path;
    f.maxBytes = maxBytes;
    f.keep = keepFiles < 1 ? 1 : keepFiles;
    return f.Open();
}

void Log(LogLevel level, std::string_view message) {
    if (level < g_level.load()) return;
    SYSTEMTIME t;
    GetLocalTime(&t);
    char prefix[64];
    const int n = std::snprintf(prefix, sizeof prefix, "%04u-%02u-%02u %02u:%02u:%02u.%03u %s [%5lu] ", t.wYear,
                                t.wMonth, t.wDay, t.wHour, t.wMinute, t.wSecond, t.wMilliseconds, LevelName(level),
                                GetCurrentThreadId());
    std::string line(prefix, static_cast<size_t>(n));
    line.append(message);
    line.push_back('\n');

    if (g_stderr) {
        std::lock_guard lock(g_stderrMutex);
        std::fwrite(line.data() + 11, 1, line.size() - 11, stderr);  // console: time without the date
    }
    auto& f = File();
    std::lock_guard lock(f.mutex);
    if (!f.file) return;
    std::fwrite(line.data(), 1, line.size(), f.file);
    std::fflush(f.file);  // a crash must not lose the last lines, which are the interesting ones
    f.size += line.size();
    if (f.maxBytes && f.size > f.maxBytes) f.Rotate();
}

}  // namespace bf
