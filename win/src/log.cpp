#include "log.hpp"
#include "platform.hpp"

#include <atomic>
#include <ctime>
#include <fcntl.h>
#include <io.h>

namespace cfc {
namespace {

std::mutex g_mu;
std::FILE* g_file = nullptr;
std::atomic<Level> g_level_atomic{Level::Norm};
std::string g_last;

// Rotation keeps the log from growing without bound in a tray app that can run
// for weeks. 1 MiB is far more than the normal-level output ever needs.
constexpr long kMaxLogBytes = 1024 * 1024;

void stamp(char* buf, std::size_t n) {
    const std::time_t t = std::time(nullptr);
    std::tm tm{};
    localtime_s(&tm, &t);
    std::strftime(buf, n, "%Y-%m-%d %H:%M:%S", &tm);
}

} // namespace

void init_log(const std::string& path) {
    std::lock_guard lock(g_mu);
    if (g_file) {
        std::fclose(g_file);
        g_file = nullptr;
    }
    // Wide Win32 APIs: the log lives beside the exe or under %LOCALAPPDATA%,
    // either of which can contain non-ASCII characters or exceed MAX_PATH.
    const std::wstring wpath = win_path_utf8(path);
    WIN32_FILE_ATTRIBUTE_DATA attr{};
    if (::GetFileAttributesExW(wpath.c_str(), GetFileExInfoStandard, &attr)) {
        const ULONGLONG size =
            (static_cast<ULONGLONG>(attr.nFileSizeHigh) << 32) | attr.nFileSizeLow;
        if (size > static_cast<ULONGLONG>(kMaxLogBytes)) {
            const std::wstring bak = wpath + L".1";
            ::DeleteFileW(bak.c_str());
            ::MoveFileExW(wpath.c_str(), bak.c_str(), MOVEFILE_REPLACE_EXISTING);
        }
    }
    HANDLE h = ::CreateFileW(wpath.c_str(), FILE_APPEND_DATA,
                             FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                             OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE)
        return;
    const int fd = ::_open_osfhandle(reinterpret_cast<intptr_t>(h), _O_APPEND | _O_BINARY);
    if (fd < 0) {
        ::CloseHandle(h);
        return;
    }
    g_file = ::_fdopen(fd, "ab");
    if (!g_file)
        ::_close(fd);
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
    if (g_file) {
        std::fflush(g_file);
        std::fclose(g_file);
        g_file = nullptr;
    }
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
        // INFO/DBG stay in the stdio buffer. Errors hit the disk immediately so
        // a crash or forced shutdown still leaves the relevant line behind;
        // shutdown_log() flushes normal lines on a clean exit.
        if (kind[0] == 'E')
            std::fflush(g_file);
    }
    ::OutputDebugStringA(line.c_str());
    ::OutputDebugStringA("\n");
}

std::string last_log_line() {
    std::lock_guard lock(g_mu);
    return g_last;
}

} // namespace cfc
