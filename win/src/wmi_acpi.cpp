#include "wmi_acpi.hpp"

#include "log.hpp"
#include "win_dll.hpp"

#include <windows.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstring>
#include <format>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace cfc::wmi {
namespace {

using pfn_open = ULONG(WINAPI*)(GUID*, ULONG, PVOID*);
using pfn_exec = ULONG(WINAPI*)(PVOID, LPCWSTR, ULONG, ULONG, PVOID, PULONG, PVOID);
using pfn_close = ULONG(WINAPI*)(PVOID);

constexpr ULONG kExecute = 0x0010;
constexpr wchar_t kInstance[] = L"ACPI\\PNP0C14\\0_0";
constexpr std::chrono::milliseconds kNativeTimeout{3000};
// Retryable init failures back off exponentially (1 s, 2 s, 4 s ... 30 s) so a
// reload loop or a lazy ensure() cannot hammer WmiOpenBlock. close() resets it.
constexpr std::chrono::milliseconds kInitRetryBase{1000};
constexpr std::chrono::milliseconds kInitRetryMax{30000};

GUID kGuid = {0xABBC0F6D, 0x8EA1, 0x11D1, {0x00, 0xA0, 0xC9, 0x06, 0x29, 0x10, 0x00, 0x00}};

// WMI init state. Everything below is touched only by the dedicated
// supervisor worker; callers communicate through invoke() (serialized by
// Supervisor::caller_mu), so concurrent open()/close()/ensure() calls cannot
// race inside the native session.
enum class InitState {
    Untried,          // no attempt yet (or reset by close())
    InProgress,       // ensure() is running on the worker
    Ready,            // g_block is open and usable
    RetryableFailure, // temporary failure (WmiOpenBlock error), backoff applies
    FatalFailure,     // advapi32 or its WMI exports are missing; retry is pointless
};

HMODULE g_lib = nullptr;
pfn_open g_open = nullptr;
pfn_exec g_exec = nullptr;
pfn_close g_close = nullptr;
PVOID g_block = nullptr;
InitState g_state = InitState::Untried;
int g_init_failures = 0;
std::chrono::steady_clock::time_point g_next_init_at{};
std::string g_error;
std::atomic<bool> g_available{false};
std::atomic<bool> g_unresponsive{false};
NativeHooks g_hooks{};

template <class Fn>
Fn void_to_fn(void* p) {
    Fn f = nullptr;
    static_assert(sizeof(f) == sizeof(p));
    std::memcpy(&f, &p, sizeof(f));
    return f;
}

void* load_library_entry(const wchar_t* name) {
    if (g_hooks.load_library)
        return g_hooks.load_library(name);
    return static_cast<void*>(::LoadLibraryW(name));
}

void free_library_entry(void* lib) {
    if (!lib)
        return;
    if (g_hooks.free_library) {
        g_hooks.free_library(lib);
        return;
    }
    ::FreeLibrary(static_cast<HMODULE>(lib));
}

void* resolve_symbol_entry(void* lib, const char* name) {
    if (g_hooks.symbol)
        return g_hooks.symbol(lib, name);
    const FARPROC proc = ::GetProcAddress(static_cast<HMODULE>(lib), name);
    void* raw = nullptr;
    static_assert(sizeof(raw) == sizeof(proc));
    std::memcpy(&raw, &proc, sizeof(raw));
    return raw;
}

struct Supervisor {
    std::mutex caller_mu;
    std::mutex mu;
    std::condition_variable cv;
    bool request_ready = false;
    bool reply_ready = false;
    bool in_task = false;
    std::uint64_t next_id = 0;
    std::uint64_t task_id = 0;
    std::uint64_t reply_id = 0;
    std::function<void()> task;
};

std::shared_ptr<Supervisor> g_supervisor;
std::once_flag g_supervisor_once;

void supervisor_worker(std::shared_ptr<Supervisor> state) {
    for (;;) {
        std::function<void()> task;
        std::uint64_t id = 0;
        {
            std::unique_lock lock(state->mu);
            state->cv.wait(lock, [&] { return state->request_ready; });
            task = std::move(state->task);
            id = state->task_id;
            state->request_ready = false;
            state->in_task = true;
        }
        try {
            task();
        } catch (...) {
            try {
                errorf("WMI supervisor task threw an exception");
            } catch (...) {
            }
        }
        {
            std::lock_guard lock(state->mu);
            state->in_task = false;
            state->reply_id = id;
            state->reply_ready = true;
        }
        state->cv.notify_all();
    }
}

void ensure_supervisor() {
    std::call_once(g_supervisor_once, [] {
        g_supervisor = std::make_shared<Supervisor>();
        std::thread([state = g_supervisor] { supervisor_worker(state); }).detach();
    });
}

// Runs one native WMI operation on the detached worker. A blocked ACPI call
// cannot be safely cancelled; after the deadline every WMI caller fails fast,
// while the worker/state stay alive until process exit.
bool invoke(std::function<void()> task) {
    ensure_supervisor();
    const auto state = g_supervisor;
    std::lock_guard call_lock(state->caller_mu);
    if (g_unresponsive.load(std::memory_order_acquire))
        return false;
    std::unique_lock lock(state->mu);
    const std::uint64_t id = ++state->next_id;
    state->task = std::move(task);
    state->task_id = id;
    state->request_ready = true;
    state->reply_ready = false;
    state->cv.notify_all();
    const bool answered = state->cv.wait_for(lock, kNativeTimeout, [&] {
        return state->reply_ready && state->reply_id == id;
    });
    if (!answered) {
        if (!g_unresponsive.exchange(true, std::memory_order_acq_rel))
            errorf("ACPI WMI operation timed out after {} ms; hardware fan state is uncertain, "
                   "further WMI calls are refused until a reload confirms the worker is idle",
                   kNativeTimeout.count());
        g_available.store(false, std::memory_order_release);
        return false;
    }
    return true;
}

// Releases every partially created resource. Must run on the worker between
// native calls, never while WMI code could still touch the block or exports.
void release_native_locked() {
    if (g_block && g_close)
        g_close(g_block);
    g_block = nullptr;
    if (g_lib)
        free_library_entry(g_lib);
    g_lib = nullptr;
    g_open = nullptr;
    g_exec = nullptr;
    g_close = nullptr;
}

bool ensure(std::string* err) {
    if (g_state == InitState::Ready && g_block) {
        g_available.store(true, std::memory_order_release);
        return true;
    }
    switch (g_state) {
    case InitState::FatalFailure:
        if (err)
            *err = g_error;
        return false;
    case InitState::RetryableFailure:
        if (std::chrono::steady_clock::now() < g_next_init_at) {
            if (err)
                *err = g_error;
            return false;
        }
        break;
    case InitState::InProgress:
        if (err)
            *err = "ACPI WMI 初始化正在进行中";
        return false;
    case InitState::Untried:
    case InitState::Ready:
        break;
    }
    g_state = InitState::InProgress;
    g_error.clear();

    const auto fail = [&](std::string message, bool retryable) -> bool {
        release_native_locked();
        g_error = std::move(message);
        g_available.store(false, std::memory_order_release);
        if (retryable) {
            g_state = InitState::RetryableFailure;
            g_init_failures = std::min(g_init_failures + 1, 16);
            const int shift = std::min(g_init_failures - 1, 5);
            auto delay = kInitRetryBase * (1 << shift);
            if (delay > kInitRetryMax)
                delay = kInitRetryMax;
            g_next_init_at = std::chrono::steady_clock::now() + delay;
        } else {
            g_state = InitState::FatalFailure;
            g_next_init_at = {};
        }
        if (err)
            *err = g_error;
        return false;
    };

    void* lib = load_library_entry(L"advapi32.dll");
    if (!lib)
        return fail("advapi32 不可用", false);
    g_lib = static_cast<HMODULE>(lib);
    g_open = void_to_fn<pfn_open>(resolve_symbol_entry(lib, "WmiOpenBlock"));
    g_exec = void_to_fn<pfn_exec>(resolve_symbol_entry(lib, "WmiExecuteMethodW"));
    g_close = void_to_fn<pfn_close>(resolve_symbol_entry(lib, "WmiCloseBlock"));
    if (!g_open || !g_exec || !g_close)
        return fail("advapi32 缺少 WMI 入口", false);

    PVOID block = nullptr;
    const ULONG rc = g_open(&kGuid, kExecute, &block);
    if (rc != ERROR_SUCCESS || !block) {
        return fail(std::format("WmiOpenBlock 失败 ({})，需要管理员运行且 BIOS 提供 WMBB", rc),
                    true);
    }
    g_block = block;
    g_state = InitState::Ready;
    g_init_failures = 0;
    g_next_init_at = {};
    g_available.store(true, std::memory_order_release);
    return true;
}

bool call_locked(ULONG method, std::uint32_t arg, std::uint8_t* out, ULONG* out_size) {
    if (!g_block)
        return false;
    ULONG size = out_size ? *out_size : 0;
    const ULONG rc = g_exec(g_block, kInstance, method, sizeof(arg), &arg, &size, out);
    if (rc != ERROR_SUCCESS || size < 4) {
        logf("WMI method 0x{:02X} failed (rc={}, in={}, out={})", method, rc, sizeof(arg), size);
        return false;
    }
    if (out_size)
        *out_size = size;
    return true;
}

} // namespace

void set_native_hooks_for_testing(NativeHooks hooks) { g_hooks = hooks; }

bool try_recover_session() {
    if (!g_unresponsive.load(std::memory_order_acquire))
        return true;
    if (!g_supervisor) {
        g_unresponsive.store(false, std::memory_order_release);
        return true;
    }
    const auto state = g_supervisor;
    std::lock_guard call_lock(state->caller_mu);
    {
        std::unique_lock lock(state->mu);
        if (state->in_task || state->request_ready)
            return false; // the timed-out native call is still running
        g_unresponsive.store(false, std::memory_order_release);
    }
    g_available.store(false, std::memory_order_release);
    log("ACPI WMI backend was previously timed out but its worker is idle again; "
        "clearing the latch for a fresh probe");
    return true;
}

bool open(std::string* err) {
    if (g_unresponsive.load(std::memory_order_acquire) && !try_recover_session()) {
        if (err)
            *err = "ACPI WMI 仍处于硬件状态不确定状态（此前的原生调用尚未返回；请重启程序后再试）";
        return false;
    }
    struct Result {
        bool ok = false;
        std::string error;
    };
    auto result = std::make_shared<Result>();
    const bool completed = invoke([result] { result->ok = ensure(&result->error); });
    if (!completed) {
        if (err)
            *err = "ACPI WMI 调用超时，硬件状态不确定";
        return false;
    }
    if (!result->ok && err)
        *err = result->error;
    return result->ok;
}

void close() {
    if (g_unresponsive.load(std::memory_order_acquire) && !try_recover_session())
        return;
    struct Result {
        bool ok = false;
    };
    auto result = std::make_shared<Result>();
    const bool completed = invoke([result] {
        // Runs on the supervisor worker, so no native WMI call can be using
        // the block or the library exports while they are released.
        release_native_locked();
        g_state = InitState::Untried;
        g_init_failures = 0;
        g_next_init_at = {};
        g_error.clear();
        g_available.store(false, std::memory_order_release);
        result->ok = true;
    });
    (void)completed;
    (void)result;
}

bool available() { return g_available.load(std::memory_order_acquire); }

bool unresponsive() { return g_unresponsive.load(std::memory_order_acquire); }

// WMBB 0x63/0x64 return 4 bytes: [0] duty, [1] local temp, [2] remote temp,
// [3] unused/reserved. There is no documented Auto/Manual status byte, and
// 0x69 returns only the method id (even when ECOK=0 skipped the write), so
// callers must not treat duty movement or a successful 0x69 as direct proof
// that firmware Auto mode was restored.
bool read_fan_info(int fan, FanInfo* out) {
    if (!out || fan < 1 || fan > 2)
        return false;
    struct Result {
        bool ok = false;
        FanInfo info;
    };
    auto result = std::make_shared<Result>();
    const bool completed = invoke([result, fan] {
        if (!ensure(nullptr))
            return;
        std::uint8_t buf[64] = {};
        ULONG size = sizeof(buf);
        if (!call_locked(static_cast<ULONG>(0x63 + fan - 1), 0, buf, &size) || size < 4)
            return;
        const std::uint32_t v = static_cast<std::uint32_t>(buf[0]) |
                                (static_cast<std::uint32_t>(buf[1]) << 8) |
                                (static_cast<std::uint32_t>(buf[2]) << 16) |
                                (static_cast<std::uint32_t>(buf[3]) << 24);
        result->info.duty = static_cast<int>(v & 0xFF);
        const int local = static_cast<int>((v >> 8) & 0xFF);
        const int remote = static_cast<int>((v >> 16) & 0xFF);
        result->info.local_c = (local >= 10 && local <= 110) ? local : -1;
        result->info.remote_c = (remote >= 10 && remote <= 110) ? remote : -1;
        result->ok = true;
    });
    if (!completed || !result->ok)
        return false;
    *out = result->info;
    return true;
}

bool read_device(std::uint8_t* out, std::size_t size) {
    if (!out || size < 32 || g_unresponsive.load(std::memory_order_acquire))
        return false;
    struct Result {
        bool ok = false;
        std::vector<std::uint8_t> data;
    };
    auto result = std::make_shared<Result>();
    result->data.resize(size);
    const bool completed = invoke([result, size] {
        if (!ensure(nullptr))
            return;
        ULONG len = static_cast<ULONG>(size);
        if (!call_locked(0x0C, 0, result->data.data(), &len) || len < 8)
            return;
        result->data.resize(len);
        result->ok = true;
    });
    if (!completed || !result->ok)
        return false;
    const std::size_t count = result->data.size() > size ? size : result->data.size();
    std::memcpy(out, result->data.data(), count);
    return true;
}

bool set_duty(int d1, int d2) {
    if (d1 < 0 || d1 > 255 || d2 < 0 || d2 > 255)
        return false;
    if (g_unresponsive.load(std::memory_order_acquire))
        return false;
    auto ok = std::make_shared<std::atomic<bool>>(false);
    const bool completed = invoke([ok, d1, d2] {
        if (!ensure(nullptr))
            return;
        const std::uint32_t arg = static_cast<std::uint32_t>(d1) |
                                  (static_cast<std::uint32_t>(d2) << 8) |
                                  (static_cast<std::uint32_t>(d2) << 16) |
                                  (static_cast<std::uint32_t>(d2) << 24);
        std::uint8_t buf[64] = {};
        ULONG size = sizeof(buf);
        ok->store(call_locked(0x68, arg, buf, &size) && size >= 4, std::memory_order_release);
    });
    return completed && ok->load(std::memory_order_acquire);
}

bool set_auto(unsigned mask) {
    if (g_unresponsive.load(std::memory_order_acquire))
        return false;
    auto ok = std::make_shared<std::atomic<bool>>(false);
    const bool completed = invoke([ok, mask] {
        if (!ensure(nullptr))
            return;
        std::uint8_t buf[64] = {};
        ULONG size = sizeof(buf);
        ok->store(call_locked(0x69, mask & 0x0F, buf, &size) && size >= 4,
                  std::memory_order_release);
    });
    return completed && ok->load(std::memory_order_acquire);
}

} // namespace cfc::wmi