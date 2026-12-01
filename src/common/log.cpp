#include <windows.h>

#include "common/log.h"

#include <atomic>
#include <cstdio>
#include <mutex>

namespace bf {
namespace {

std::atomic<LogLevel> g_level{LogLevel::Info};
std::mutex g_mutex;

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

void Log(LogLevel level, std::string_view message) {
    if (level < g_level.load()) return;
    SYSTEMTIME t;
    GetLocalTime(&t);
    std::lock_guard lock(g_mutex);
    std::fprintf(stderr, "%02u:%02u:%02u.%03u %s [%5lu] %.*s\n", t.wHour, t.wMinute, t.wSecond, t.wMilliseconds,
                 LevelName(level), GetCurrentThreadId(), static_cast<int>(message.size()), message.data());
}

}  // namespace bf
