// Per-session, per-channel MSR access through the PawnIO IntelMSR module.
//
// PawnIO exposes independent module instances per pawnio_open() handle; this
// process already opens several handles concurrently (HybridEc LpcACPIEC and
// the MSR module). Each channel below keeps its own lock (calls on one handle
// are still serialized - the lock is not removed) and its own handle, so a
// non-critical energy/debug call that never returns can only hang its own
// auxiliary channel; the critical CPU temperature channel has a separate lock
// and keeps working. Reload constructs a fresh Session with fresh handles.
#include "msr.hpp"
#include "log.hpp"
#include "win_dll.hpp"

#include <windows.h>

#include <algorithm>
#include <atomic>
#include <cstdarg>
#include <mutex>
#include <string>
#include <vector>

namespace cfc::msr {
namespace {

using pfn_open = HRESULT(STDAPICALLTYPE*)(PHANDLE);
using pfn_load = HRESULT(STDAPICALLTYPE*)(HANDLE, const UCHAR*, SIZE_T);
using pfn_exec = HRESULT(STDAPICALLTYPE*)(HANDLE, PCSTR, const ULONG64*, SIZE_T, PULONG64,
                                          SIZE_T, PSIZE_T);
using pfn_close = HRESULT(STDAPICALLTYPE*)(HANDLE);

std::mutex g_hooks_mu;
TestHooks g_hooks;

struct Channel {
    std::mutex mu;
    HMODULE lib = nullptr;
    HANDLE handle = nullptr;
    pfn_open open = nullptr;
    pfn_load load = nullptr;
    pfn_exec exec = nullptr;
    pfn_close close = nullptr;
    bool ready = false;
    bool failed = false;
    std::string error;
};

std::wstring exe_dir() {
    wchar_t buf[MAX_PATH] = {};
    ::GetModuleFileNameW(nullptr, buf, MAX_PATH);
    std::wstring p(buf);
    const auto pos = p.find_last_of(L"\\/");
    return pos == std::wstring::npos ? L"." : p.substr(0, pos);
}

bool read_module_blob(std::vector<UCHAR>& blob) {
    const std::wstring dir = exe_dir();
    // Prefer PawnIO's admin-only install directory; the portable copy next to
    // the exe is the last resort.
    const std::wstring candidates[] = {
        L"C:\\Program Files\\PawnIO\\modules\\IntelMSR.bin",
        L"C:\\Program Files\\PawnIO\\IntelMSR.bin",
        dir + L"\\IntelMSR.bin",
    };
    for (const auto& p : candidates) {
        HANDLE f = ::CreateFileW(p.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING,
                                 FILE_ATTRIBUTE_NORMAL, nullptr);
        if (f == INVALID_HANDLE_VALUE)
            continue;
        LARGE_INTEGER size{};
        const bool size_ok = ::GetFileSizeEx(f, &size) && size.QuadPart > 0 &&
                             size.QuadPart <= 64LL * 1024 * 1024;
        if (!size_ok) {
            ::CloseHandle(f);
            continue;
        }
        std::vector<UCHAR> candidate(static_cast<std::size_t>(size.QuadPart));
        DWORD got = 0;
        const BOOL read_ok =
            ::ReadFile(f, candidate.data(), static_cast<DWORD>(candidate.size()), &got, nullptr);
        ::CloseHandle(f);
        if (!read_ok || got != candidate.size())
            continue;
        blob = std::move(candidate);
        return true;
    }
    return false;
}

void release_channel_locked(Channel& ch, const TestHooks& hooks) {
    if (ch.handle) {
        if (hooks.close)
            hooks.close(ch.handle);
        else if (ch.close)
            ch.close(ch.handle);
        ch.handle = nullptr;
    }
    if (ch.lib) {
        ::FreeLibrary(ch.lib);
        ch.lib = nullptr;
    }
    ch.open = nullptr;
    ch.load = nullptr;
    ch.exec = nullptr;
    ch.close = nullptr;
    ch.ready = false;
}

bool init_channel_locked(Channel& ch, const TestHooks& hooks, std::string* err) {
    if (ch.ready)
        return true;
    if (ch.failed) {
        if (err)
            *err = ch.error;
        return false;
    }
    const auto fail = [&](std::string message) -> bool {
        release_channel_locked(ch, hooks);
        ch.failed = true;
        ch.error = std::move(message);
        if (err)
            *err = ch.error;
        return false;
    };

    if (hooks.open) {
        void* h = nullptr;
        const long hr = hooks.open(&h);
        if (hr < 0 || !h)
            return fail("pawnio_open 失败，请用管理员运行");
        ch.handle = static_cast<HANDLE>(h);
        ch.ready = true;
        return true;
    }

    ch.lib = ::LoadLibraryW(L"C:\\Program Files\\PawnIO\\PawnIOLib.dll");
    if (!ch.lib)
        return fail("PawnIOLib.dll 未安装（需要 PawnIO）");
    ch.open = cfc::dll_symbol<pfn_open>(ch.lib, "pawnio_open");
    ch.load = cfc::dll_symbol<pfn_load>(ch.lib, "pawnio_load");
    ch.exec = cfc::dll_symbol<pfn_exec>(ch.lib, "pawnio_execute");
    ch.close = cfc::dll_symbol<pfn_close>(ch.lib, "pawnio_close");
    if (!ch.open || !ch.load || !ch.exec || !ch.close)
        return fail("PawnIOLib 导出缺失");

    const HRESULT hr = ch.open(&ch.handle);
    if (FAILED(hr) || !ch.handle) {
        ch.handle = nullptr;
        return fail("pawnio_open 失败，请用管理员运行");
    }
    std::vector<UCHAR> blob;
    if (!read_module_blob(blob))
        return fail("IntelMSR.bin 未找到");
    if (FAILED(ch.load(ch.handle, blob.data(), blob.size())))
        return fail("IntelMSR.bin 加载失败");
    ch.ready = true;
    return true;
}

bool read_channel_locked(Channel& ch, const TestHooks& hooks, std::uint32_t index,
                         std::uint64_t* value) {
    if (!ch.ready)
        return false;
    if (hooks.read_msr) {
        std::uint64_t v = 0;
        const long hr = hooks.read_msr(ch.handle, index, &v);
        if (hr < 0)
            return false;
        if (value)
            *value = v;
        return true;
    }
    if (!ch.exec || !ch.handle)
        return false;
    ULONG64 in[1] = {static_cast<ULONG64>(index)};
    ULONG64 out[1] = {0};
    SIZE_T ret = 0;
    const HRESULT hr = ch.exec(ch.handle, "ioctl_read_msr", in, 1, out, 1, &ret);
    // PawnIO reports how many output elements it wrote. A zero-length reply is
    // not a valid MSR reading even when the call itself reports success.
    if (FAILED(hr) || ret < 1)
        return false;
    if (value)
        *value = out[0];
    return true;
}

} // namespace

void set_test_hooks(TestHooks hooks) {
    std::lock_guard lock(g_hooks_mu);
    g_hooks = std::move(hooks);
}

struct Session::Impl {
    TestHooks hooks;
    std::unique_ptr<Channel> critical;
    std::unique_ptr<Channel> aux;
    std::mutex aux_init_mu;
    bool aux_initialized = false;
    std::atomic<bool> aux_failed{false};

    Impl() : critical(new Channel), aux(new Channel) {
        std::lock_guard lock(g_hooks_mu);
        hooks = g_hooks;
    }

    ~Impl() {
        release_for_destructor(critical);
        release_for_destructor(aux);
    }

    // Never blocks: if a native call is still stuck inside the channel, the
    // channel (handle + module) is leaked on purpose instead of being freed
    // under the running call. In normal operation the timed task keeps the
    // owning sensors (and therefore this Session) alive until the call returns.
    void release_for_destructor(std::unique_ptr<Channel>& ch) {
        if (!ch)
            return;
        if (ch->mu.try_lock()) {
            release_channel_locked(*ch, hooks);
            ch->mu.unlock();
            ch.reset();
        } else {
            (void)ch.release();
        }
    }
};

Session::Session() : impl_(std::make_unique<Impl>()) {}
Session::~Session() = default;

bool Session::init(std::string* err) {
    std::lock_guard lock(impl_->critical->mu);
    return init_channel_locked(*impl_->critical, impl_->hooks, err);
}

bool Session::read(std::uint32_t index, std::uint64_t* value) {
    std::lock_guard lock(impl_->critical->mu);
    return read_channel_locked(*impl_->critical, impl_->hooks, index, value);
}

bool Session::read_aux(std::uint32_t index, std::uint64_t* value) {
    {
        std::lock_guard init_lock(impl_->aux_init_mu);
        if (!impl_->aux_initialized) {
            impl_->aux_initialized = true;
            std::lock_guard lock(impl_->aux->mu);
            std::string why;
            if (!init_channel_locked(*impl_->aux, impl_->hooks, &why)) {
                impl_->aux_failed.store(true, std::memory_order_release);
                logf("MSR auxiliary channel unavailable (energy/debug isolated): {}", why);
            }
        }
    }
    if (impl_->aux_failed.load(std::memory_order_acquire))
        return false;
    std::lock_guard lock(impl_->aux->mu);
    return read_channel_locked(*impl_->aux, impl_->hooks, index, value);
}

bool Session::aux_unavailable() const {
    return impl_->aux_failed.load(std::memory_order_acquire);
}

} // namespace cfc::msr