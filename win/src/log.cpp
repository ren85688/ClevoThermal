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
// When rotation fails (the file is held open without delete sharing), grow by
// this much before trying again instead of hammering the filesystem per line.
constexpr unsigned long long kRotationRetryBytes = 256 * 1024;
constexpr auto kOpenRetryInterval = std::chrono::seconds(1);
unsigned long long g_written = 0;
// Size at which the next rotation is attempted. Usually kMaxLogBytes; raised
// after a failed rotation, and reset whenever a file is (re)opened.
unsigned long long g_rotate_at = kMaxLogBytes;
std::chrono::steady_clock::time_point g_next_open_retry{};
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
    const auto fail = [] {
        g_file = nullptr;
        g_written = 0;
        g_rotate_at = kMaxLogBytes;
        g_next_open_retry = std::chrono::steady_clock::now() + kOpenRetryInterval;
        return false;
    };
    // Wide Win32 APIs: the log lives beside the exe or under %LOCALAPPDATA%,
    // either of which can contain non-ASCII characters or exceed MAX_PATH.
    const std::wstring wpath = win_path_utf8(path);
    HANDLE h = ::CreateFileW(wpath.c_str(), FILE_APPEND_DATA | FILE_READ_ATTRIBUTES,
                             FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                             OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE)
        return fail();
    // Seed the rotation accounting from the bytes already on disk, otherwise a
    // log left behind by a previous process would not rotate until another full
    // Megabyte had been appended.
    LARGE_INTEGER existing{};
    if (!::GetFileSizeEx(h, &existing) || existing.QuadPart < 0)
        existing.QuadPart = 0;
    const int fd = ::_open_osfhandle(reinterpret_cast<intptr_t>(h), _O_APPEND | _O_BINARY);
    if (fd < 0) {
        ::CloseHandle(h);
        return fail();
    }
    g_file = ::_fdopen(fd, "ab");
    if (!g_file) {
        ::_close(fd);
        return fail();
    }
    g_written = static_cast<unsigned long long>(existing.QuadPart);
    g_rotate_at = kMaxLogBytes;
    g_next_open_retry = {};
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
    const BOOL moved = ::MoveFileExW(wpath.c_str(), bak.c_str(), MOVEFILE_REPLACE_EXISTING);
    const DWORD move_error = moved ? ERROR_SUCCESS : ::GetLastError();
    if (moved || move_error == ERROR_FILE_NOT_FOUND) {
        // Normal rotation, or the old log was deleted/renamed externally while
        // open: start a fresh file at the configured path. open_locked seeds
        // g_written from whatever is actually there now.
        open_locked(g_log_path);
        return;
    }
    // Rotation failed (another process holds the log without delete sharing,
    // permissions, ...). Reopen the existing file so logging continues and back
    // off the next attempt by another chunk instead of retrying on every line.
    open_locked(g_log_path);
    if (g_file)
        g_rotate_at = g_written + kRotationRetryBytes;
}

} // namespace

void init_log(const std::string& path) {
    std::lock_guard lock(g_mu);
    close_locked();
    g_log_path = path;
    g_next_open_retry = {};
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
    const auto now = std::chrono::steady_clock::now();
    // Recover from a transient open failure (for example the log was locked
    // during rotation) without waiting for the next init_log().
    if (!g_file && !g_log_path.empty() && now >= g_next_open_retry)
        open_locked(g_log_path);
    if (g_file) {
        std::fprintf(g_file, "%s\n", line.c_str());
        g_written += line.size() + 1;
        // INFO/DBG stay in the stdio buffer. Errors hit the disk immediately so
        // a crash or forced shutdown still leaves the relevant line behind, but
        // at most once per second; shutdown_log() flushes the rest on exit.
        if (kind[0] == 'E') {
            if (now - g_last_error_flush >= std::chrono::seconds(1)) {
                std::fflush(g_file);
                g_last_error_flush = now;
            }
        }
        // Runtime rotation: the tray app can run for weeks, so the size limit
        // must be enforced while logging, not only in init_log().
        if (g_written > g_rotate_at)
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