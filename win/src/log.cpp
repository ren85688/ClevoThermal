#include "log.hpp"
#include "platform.hpp"

#include <atomic>
#include <chrono>
#include <ctime>
#include <fcntl.h>
#include <io.h>
#include <string>

namespace cfc {
namespace {

std::mutex g_mu;
std::FILE* g_file = nullptr;
std::string g_log_path;
std::atomic<Level> g_level_atomic{Level::Norm};
std::string g_last;

// Rotation keeps the log from growing without bound in a tray app that can run
// for weeks. 1 MiB is far more than the normal-level output ever needs.
constexpr unsigned long long kMaxLogBytes = 1024 * 1024;
unsigned long long g_written = 0;
// Error lines are flushed eagerly so a crash keeps them, but a repeated error
// storm must not force a synchronous disk write on every line.
std::chrono::steady_clock::time_point g_last_error_flush{};

void stamp(char* buf, std::size_t n) {
    const std::time_t t = std::time(nullptr);
    std::tm tm{};
    localtime_s(&tm, &t);
    std::strftime(buf, n, "%Y-%m-%d %H:%M:%S", &tm);
}

void close_locked() {
    if (g_file) {
        std::fflush(g_file);
        std::fclose(g_file);
        g_file = nullptr;
    }
}

bool open_locked(const std::string& path) {
    // Wide Win32 APIs: the log lives beside the exe or under %LOCALAPPDATA%,
    // either of which can contain non-ASCII characters or exceed MAX_PATH.
    const std::wstring wpath = win_path_utf8(path);
    HANDLE h = ::CreateFileW(wpath.c_str(), FILE_APPEND_DATA,
                             FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                             OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE)
        return false;
    const int fd = ::_open_osfhandle(reinterpret_cast<intptr_t>(h), _O_APPEND | _O_BINARY);
    if (fd < 0) {
        ::CloseHandle(h);
        return false;
    }
    g_file = ::_fdopen(fd, "ab");
    if (!g_file) {
        ::_close(fd);
        return false;
    }
    g_written = 0;
    return true;
}

// Caller holds g_mu. Closes the current file, moves it to <path>.1 and reopens.
void rotate_locked() {
    if (g_log_path.empty())
        return;
    close_locked();
    const std::wstring wpath = win_path_utf8(g_log_path);
    const std::wstring bak = wpath + L".1";
    ::DeleteFileW(bak.c_str());
    ::MoveFileExW(wpath.c_str(), bak.c_str(), MOVEFILE_REPLACE_EXISTING);
    open_locked(g_log_path);
}

} // namespace

void init_log(const std::string& path) {
    std::lock_guard lock(g_mu);
    close_locked();
    g_log_path = path;
    const std::wstring wpath = win_path_utf8(path);
    WIN32_FILE_ATTRIBUTE_DATA attr{};
    if (::GetFileAttributesExW(wpath.c_str(), GetFileExInfoStandard, &attr)) {
        const ULONGLONG size =
            (static_cast<ULONGLONG>(attr.nFileSizeHigh) << 32) | attr.nFileSizeLow;
        if (size > kMaxLogBytes) {
            const std::wstring bak = wpath + L".1";
            ::DeleteFileW(bak.c_str());
            ::MoveFileExW(wpath.c_str(), bak.c_str(), MOVEFILE_REPLACE_EXISTING);
        }
    }
    open_locked(path);
}

void set_level(Level lv) {
    g_level_atomic.store(lv, std::memory_order_release);
}

Level level() { return g_level_atomic.load(std::memory_order_acquire); }

bool debug_enabled() {
    return g_level_atomic.load(std::memory_order_relaxed) == Level::Debug;
}

void shutdown_log() {
    std::lock_guard lock(g_mu);
    close_locked();
}

void log_line(const char* kind, std::string_view msg) {
    char ts[32]{};
    stamp(ts, sizeof(ts));

    std::string line;
    line.reserve(msg.size() + 48);
    line.append(ts).append(" [").append(kind).append("] ").append(msg);

    std::lock_guard lock(g_mu);
    g_last.assign(msg);
    if (g_file) {
        std::fprintf(g_file, "%s\n", line.c_str());
        g_written += line.size() + 1;
        // INFO/DBG stay in the stdio buffer. Errors hit the disk immediately so
        // a crash or forced shutdown still leaves the relevant line behind, but
        // at most once per second; shutdown_log() flushes the rest on exit.
        if (kind[0] == 'E') {
            const auto now = std::chrono::steady_clock::now();
            if (now - g_last_error_flush >= std::chrono::seconds(1)) {
                std::fflush(g_file);
                g_last_error_flush = now;
            }
        }
        // Runtime rotation: the tray app can run for weeks, so the size limit
        // must be enforced while logging, not only in init_log().
        if (g_written > kMaxLogBytes)
            rotate_locked();
    }
    ::OutputDebugStringA(line.c_str());
    ::OutputDebugStringA("\n");
}

std::string last_log_line() {
    std::lock_guard lock(g_mu);
    return g_last;
}

} // namespace cfc