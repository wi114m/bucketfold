#pragma once

// Minimal thread-safe logger. Stage 4 adds a log file with rotation; the call sites stay the same.

#include <string>
#include <string_view>

namespace bf {

enum class LogLevel { Debug = 0, Info = 1, Warn = 2, Error = 3 };

void SetLogLevel(LogLevel level);
LogLevel GetLogLevel();
void Log(LogLevel level, std::string_view message);

inline void LogDebug(std::string_view m) { Log(LogLevel::Debug, m); }
inline void LogInfo(std::string_view m) { Log(LogLevel::Info, m); }
inline void LogWarn(std::string_view m) { Log(LogLevel::Warn, m); }
inline void LogError(std::string_view m) { Log(LogLevel::Error, m); }

}  // namespace bf
