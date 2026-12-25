#include "pch.hpp"

#include "log.hpp"
#include "platform.hpp"
#include "timed_executor.hpp"
#include "win_dll.hpp"

#include <windows.h>

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <memory>
#include <string>
#include <vector>

namespace cfc::pch {
namespace {

using pfn_open = long(__stdcall*)(HANDLE*);
using pfn_load = long(__stdcall*)(HANDLE, const unsigned char*, size_t);
using pfn_exec = long(__stdcall*)(HANDLE, const char*, const unsigned long long*, size_t,
                                  unsigned long long*, size_t, size_t*);
using pfn_close = long(__stdcall*)(HANDLE);

struct State {
    HMODULE lib = nullptr;
    HANDLE handle = nullptr;
    pfn_exec exec = nullptr;
    pfn_close close = nullptr;
    bool failed = false;
    std::string why;
};

State& state() {
    static State s;
    return s;
}

void release(State& s) {
    if (s.handle && s.close)
        s.close(s.handle);
    s.handle = nullptr;
    if (s.lib)
        ::FreeLibrary(s.lib);
    s.lib = nullptr;
    s.exec = nullptr;
    s.close = nullptr;
}

std::mutex g_mu;
int g_cache_c = -1;
bool g_cache_ok = false;
std::string g_cache_why;
ULONGLONG g_cache_at = 0;

bool read_file(const std::wstring& path, std::vector<unsigned char>& out) {
    HANDLE f = ::CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0,
                             nullptr);
    if (f == INVALID_HANDLE_VALUE)
        return false;
    LARGE_INTEGER sz{};
    if (!::GetFileSizeEx(f, &sz) || sz.QuadPart <= 0 || sz.QuadPart > 1 << 20) {
        ::CloseHandle(f);
        return false;
    }
    out.resize(static_cast<std::size_t>(sz.QuadPart));
    DWORD got = 0;
    const bool ok = ::ReadFile(f, out.data(), static_cast<DWORD>(out.size()), &got, nullptr) &&
                    got == out.size();
    ::CloseHandle(f);
    return ok;
}

// IntelPCHThermal.bin: next to cfc.exe first, then PawnIO's own directories.
bool find_module(std::vector<unsigned char>& blob, std::string* why) {
    const std::wstring dir = exe_dir().wstring();
    const std::wstring candidates[] = {
        L"C:\\Program Files\\PawnIO\\modules\\IntelPCHThermal.bin",
        L"C:\\Program Files\\PawnIO\\IntelPCHThermal.bin",
        dir + L"\\IntelPCHThermal.bin",
    };
    for (const auto& path : candidates) {
        if (read_file(path, blob))
            return true;
    }
    if (why)
        *why = "IntelPCHThermal.bin 未找到（发布包内附带，或安装 PawnIO 模块）";
    return false;
}

bool init(std::string* why) {
    State& s = state();
    if (s.handle)
        return true;
    if (s.failed) {
        if (why)
            *why = s.why;
        return false;
    }

    s.lib = ::LoadLibraryW(L"C:\\Program Files\\PawnIO\\PawnIOLib.dll");
    if (!s.lib) {
        s.failed = true;
        s.why = "PawnIOLib.dll 未安装（需要 PawnIO）";
        if (why)
            *why = s.why;
        return false;
    }
    auto open = cfc::dll_symbol<pfn_open>(s.lib, "pawnio_open");
    auto load = cfc::dll_symbol<pfn_load>(s.lib, "pawnio_load");
    s.exec = cfc::dll_symbol<pfn_exec>(s.lib, "pawnio_execute");
    s.close = cfc::dll_symbol<pfn_close>(s.lib, "pawnio_close");
    if (!open || !load || !s.exec || !s.close) {
        s.failed = true;
        s.why = "PawnIOLib 导出缺失";
        if (why)
            *why = s.why;
        release(s);
        return false;
    }

    std::vector<unsigned char> blob;
    if (!find_module(blob, &s.why)) {
        s.failed = true;
        if (why)
            *why = s.why;
        release(s);
        return false;
    }
    if (open(&s.handle) < 0) {
        s.handle = nullptr;
        s.failed = true;
        s.why = "PawnIO 打开失败（需要管理员权限）";
        if (why)
            *why = s.why;
        release(s);
        return false;
    }
    if (load(s.handle, blob.data(), blob.size()) < 0) {
        s.failed = true;
        s.why = "IntelPCHThermal 模块加载失败";
        if (why)
            *why = s.why;
        release(s);
        return false;
    }
    logf("PCH thermal module loaded");
    return true;
}

// Route 1: documented PCI thermal BAR, 9-bit reading in 0.5 C steps, -50 C offset.
// Route 2: fixed PWRM window, bit 9 marks a valid reading, bits 7:0 are integer C.
bool decode(unsigned long long raw, unsigned long long route, int* celsius, std::string* why) {
    if (route == 1) {
        const int value = static_cast<int>((raw & 0x1FF) / 2) - 50;
        if (value < -40 || value > 130) {
            if (why)
                *why = "PCH 温度超出范围";
            return false;
        }
        *celsius = value;
        return true;
    }
    if (route == 2) {
        if ((raw & 0x200) == 0) {
            if (why)
                *why = "PCH 温度寄存器未就绪";
            return false;
        }
        const int value = static_cast<int>(raw & 0xFF);
        if (value < 1 || value > 110) {
            if (why)
                *why = "PCH 温度超出范围";
            return false;
        }
        *celsius = value;
        return true;
    }
    if (why)
        *why = "PCH 温度路由未知";
    return false;
}

} // namespace

namespace {
TimedExecutor& executor() {
    // Deliberately process-lifetime: a timed-out native call holds its own
    // reference to the executor state and must outlive any UI object.
    static TimedExecutor* const instance =
        new TimedExecutor(std::chrono::milliseconds(3500), "PCH temperature read");
    return *instance;
}
} // namespace

bool read_native(int* celsius, std::string* why, unsigned cache_ms) {
    std::lock_guard lock(g_mu);
    const ULONGLONG now = ::GetTickCount64();
    const unsigned cache = cache_ms < 500 ? 500 : cache_ms;
    if (g_cache_at && now - g_cache_at < cache) {
        if (g_cache_ok) {
            if (celsius)
                *celsius = g_cache_c;
            return true;
        }
        if (why)
            *why = g_cache_why;
        return false;
    }
    g_cache_at = now;
    g_cache_ok = false;
    g_cache_why.clear();

    auto fail = [&](const std::string& reason) {
        g_cache_why = reason;
        if (why)
            *why = reason;
        return false;
    };

    if (!init(&g_cache_why))
        return fail(g_cache_why);

    unsigned long long out[2] = {0, 0};
    size_t ret = 0;
    const long hr = state().exec(state().handle, "ioctl_read_raw", nullptr, 0, out, 2, &ret);
    if (hr != 0 || ret != 2)
        return fail("PCH 温度读取失败");

    int value = 0;
    std::string reason;
    if (!decode(out[0], out[1], &value, &reason))
        return fail(reason);

    g_cache_ok = true;
    g_cache_c = value;
    if (celsius)
        *celsius = value;
    return true;
}

void shutdown_native() {
    std::lock_guard lock(g_mu);
    State& s = state();
    release(s);
    s.failed = false;
    s.why.clear();
    g_cache_at = 0;
    g_cache_ok = false;
    g_cache_why.clear();
}

bool read(int* celsius, std::string* why, unsigned cache_ms) {
    struct Result {
        bool ok = false;
        int celsius = 0;
        std::string why;
    };
    auto result = std::make_shared<Result>();
    TimedExecutor& ex = executor();
    if (ex.unresponsive() && !ex.try_recover()) {
        if (why)
            *why = "PCH 温度读取超时；PawnIO 调用可能卡死";
        return false;
    }
    const auto status = ex.run_result([result, cache_ms] {
        result->ok = read_native(&result->celsius, &result->why, cache_ms);
    });
    if (status != TimedExecutor::RunResult::Ok) {
        if (why) {
            if (status == TimedExecutor::RunResult::Timeout)
                *why = "PCH 温度读取超时；PawnIO 调用可能卡死";
            else if (status == TimedExecutor::RunResult::TaskException)
                *why = "PCH 读取内部异常";
            else
                *why = "PCH 读取被中止";
        }
        return false;
    }
    if (!result->ok) {
        if (why)
            *why = result->why;
        return false;
    }
    if (celsius)
        *celsius = result->celsius;
    return true;
}

void shutdown() {
    auto done = std::make_shared<bool>(false);
    if (executor().run([done] {
            shutdown_native();
            *done = true;
        })) {
        (void)*done;
    }
}

} // namespace cfc::pch
