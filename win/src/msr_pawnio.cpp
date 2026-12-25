#include "msr.hpp"
#include "win_dll.hpp"

#include <windows.h>

#include <mutex>
#include <vector>

namespace cfc::msr {
namespace {

using pfn_open = HRESULT(STDAPICALLTYPE*)(PHANDLE);
using pfn_load = HRESULT(STDAPICALLTYPE*)(HANDLE, const UCHAR*, SIZE_T);
using pfn_exec = HRESULT(STDAPICALLTYPE*)(HANDLE, PCSTR, const ULONG64*, SIZE_T, PULONG64,
                                          SIZE_T, PSIZE_T);
using pfn_close = HRESULT(STDAPICALLTYPE*)(HANDLE);

HMODULE g_lib = nullptr;
HANDLE g_handle = nullptr;
pfn_open g_open = nullptr;
pfn_load g_load = nullptr;
pfn_exec g_exec = nullptr;
pfn_close g_close = nullptr;
std::mutex g_mu;
bool g_ready = false;

void release_locked() {
    if (g_handle && g_close)
        g_close(g_handle);
    g_handle = nullptr;
    if (g_lib)
        ::FreeLibrary(g_lib);
    g_lib = nullptr;
    g_open = nullptr;
    g_load = nullptr;
    g_exec = nullptr;
    g_close = nullptr;
    g_ready = false;
}

std::wstring exe_dir() {
    wchar_t buf[MAX_PATH] = {};
    ::GetModuleFileNameW(nullptr, buf, MAX_PATH);
    std::wstring p(buf);
    const auto pos = p.find_last_of(L"\\/");
    return pos == std::wstring::npos ? L"." : p.substr(0, pos);
}

} // namespace

bool init(std::string* err) {
    std::lock_guard lock(g_mu);
    if (g_ready)
        return true;

    g_lib = ::LoadLibraryW(L"C:\\Program Files\\PawnIO\\PawnIOLib.dll");
    if (!g_lib) {
        if (err)
            *err = "PawnIOLib.dll 未安装（需要 PawnIO）";
        return false;
    }
    g_open = cfc::dll_symbol<pfn_open>(g_lib, "pawnio_open");
    g_load = cfc::dll_symbol<pfn_load>(g_lib, "pawnio_load");
    g_exec = cfc::dll_symbol<pfn_exec>(g_lib, "pawnio_execute");
    g_close = cfc::dll_symbol<pfn_close>(g_lib, "pawnio_close");
    if (!g_open || !g_load || !g_exec || !g_close) {
        if (err)
            *err = "PawnIOLib 导出缺失";
        release_locked();
        return false;
    }

    const HRESULT hr = g_open(&g_handle);
    if (FAILED(hr)) {
        g_handle = nullptr;
        if (err)
            *err = "pawnio_open 失败，请用管理员运行";
        release_locked();
        return false;
    }

    const std::wstring dir = exe_dir();
    // Prefer PawnIO's admin-only install directory; the portable copy next to
    // the exe is the last resort.
    const std::wstring candidates[] = {
        L"C:\\Program Files\\PawnIO\\modules\\IntelMSR.bin",
        L"C:\\Program Files\\PawnIO\\IntelMSR.bin",
        dir + L"\\IntelMSR.bin",
    };
    std::vector<UCHAR> blob;
    for (const auto& p : candidates) {
        HANDLE f = ::CreateFileW(p.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr,
                                 OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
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
        break;
    }
    if (blob.empty()) {
        if (err)
            *err = "IntelMSR.bin 未找到";
        release_locked();
        return false;
    }
    if (FAILED(g_load(g_handle, blob.data(), blob.size()))) {
        if (err)
            *err = "IntelMSR.bin 加载失败";
        release_locked();
        return false;
    }

    g_ready = true;
    return true;
}

bool read(std::uint32_t index, std::uint64_t* value) {
    std::lock_guard lock(g_mu);
    if (!g_ready || !g_exec || !g_handle)
        return false;
    ULONG64 in[1] = {static_cast<ULONG64>(index)};
    ULONG64 out[1] = {0};
    SIZE_T ret = 0;
    const HRESULT hr = g_exec(g_handle, "ioctl_read_msr", in, 1, out, 1, &ret);
    // PawnIO reports how many output elements it wrote. A zero-length reply is
    // not a valid MSR reading even when the call itself reports success.
    if (FAILED(hr) || ret < 1)
        return false;
    if (value)
        *value = out[0];
    return true;
}

} // namespace cfc::msr
