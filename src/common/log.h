#pragma once

// Thread-safe logger: stderr (when there is a console) and an optional log file with size-based
// rotation (bucketfold.log -> bucketfold.1.log -> ... ).

#include <cstdint>
#include <string>
#include <string_view>

#include "common/result.h"

namespace bf {

enum class LogLevel { Debug = 0, Info = 1, Warn = 2, Error = 3 };

void SetLogLevel(LogLevel level);
LogLevel GetLogLevel();
// "debug" | "info" | "warn" | "error" (anything else: info).
LogLevel ParseLogLevel(std::string_view name);

// Starts writing to `path` (directories are created). Rotates when the file exceeds maxBytes,
// keeping `keepFiles` old files. Returns false if the file cannot be opened.
bool SetLogFile(const std::wstring& path, uint64_t maxBytes = 5u << 20, int keepFiles = 3);
void SetLogToStderr(bool enabled);

void Log(LogLevel level, std::string_view message);

inline void LogDebug(std::string_view m) { Log(LogLevel::Debug, m); }
inline void LogInfo(std::string_view m) { Log(LogLevel::Info, m); }
inline void LogWarn(std::string_view m) { Log(LogLevel::Warn, m); }
inline void LogError(std::string_view m) { Log(LogLevel::Error, m); }

// For results that cannot be handled better than reporting them (bookkeeping writes).
inline void LogIfFailed(const Status& st, std::string_view what) {
    if (!st) LogError(std::string(what) + ": " + st.error().ToString());
}

}  // namespace bf
