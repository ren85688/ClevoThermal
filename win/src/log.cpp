#include "log.hpp"
#include "platform.hpp"

#include <atomic>
#include <ctime>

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
    if (std::FILE* f = std::fopen(path.c_str(), "rb")) {
        std::fseek(f, 0, SEEK_END);
        const long size = std::ftell(f);
        std::fclose(f);
        if (size > kMaxLogBytes) {
            std::string bak = path + ".1";
            std::remove(bak.c_str());
            std::rename(path.c_str(), bak.c_str());
        }
    }
    g_file = std::fopen(path.c_str(), "ab");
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
