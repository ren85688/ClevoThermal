// Logging: one line per event to cfc.log next to the exe (or %LOCALAPPDATA%),
// mirrored to the debugger and kept in memory for the status window.
#pragma once

#include <cstdio>
#include <format>
#include <mutex>
#include <string>
#include <string_view>

namespace cfc {

enum class Level { Norm, Debug };

void init_log(const std::string& path);
void shutdown_log();
void set_level(Level lv);
Level level();
bool debug_enabled();

// Writes one already formatted line. kind is "ERR", "INF" or "DBG".
void log_line(const char* kind, std::string_view msg);

// Last line written, for the GUI status bar. Empty before the first line.
std::string last_log_line();

inline void error(std::string_view msg) { log_line("ERR", msg); }

template <class... Args>
inline void errorf(std::format_string<Args...> fmt, Args&&... args) {
    log_line("ERR", std::format(fmt, std::forward<Args>(args)...));
}

inline void log(std::string_view msg) { log_line("INF", msg); }

template <class... Args>
inline void logf(std::format_string<Args...> fmt, Args&&... args) {
    log_line("INF", std::format(fmt, std::forward<Args>(args)...));
}

inline void debug(std::string_view msg) {
    if (debug_enabled())
        log_line("DBG", msg);
}

template <class... Args>
inline void debugf(std::format_string<Args...> fmt, Args&&... args) {
    if (debug_enabled())
        log_line("DBG", std::format(fmt, std::forward<Args>(args)...));
}

} // namespace cfc
