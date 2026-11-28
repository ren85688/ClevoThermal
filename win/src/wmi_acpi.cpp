#include "wmi_acpi.hpp"

#include "log.hpp"

#include <windows.h>

#include <format>
#include <mutex>

namespace cfc::wmi {
namespace {

using pfn_open = ULONG(WINAPI*)(GUID*, ULONG, PVOID*);
using pfn_exec = ULONG(WINAPI*)(PVOID, LPCWSTR, ULONG, ULONG, PVOID, PULONG, PVOID);
using pfn_close = ULONG(WINAPI*)(PVOID);

constexpr ULONG kExecute = 0x0010;
constexpr wchar_t kInstance[] = L"ACPI\\PNP0C14\\0_0";

GUID kGuid = {0xABBC0F6D, 0x8EA1, 0x11D1, {0x00, 0xA0, 0xC9, 0x06, 0x29, 0x10, 0x00, 0x00}};

std::mutex g_mu;
HMODULE g_lib = nullptr;
pfn_open g_open = nullptr;
pfn_exec g_exec = nullptr;
pfn_close g_close = nullptr;
PVOID g_block = nullptr;
bool g_tried = false;
std::string g_error;

bool ensure(std::string* err) {
    if (g_block)
        return true;
    if (g_tried) {
        if (err)
            *err = g_error;
        return false;
    }
    g_tried = true;

    g_lib = ::LoadLibraryW(L"advapi32.dll");
    if (!g_lib) {
        g_error = "advapi32 不可用";
    } else {
        g_open = reinterpret_cast<pfn_open>(reinterpret_cast<void (*)()>(
            ::GetProcAddress(g_lib, "WmiOpenBlock")));
        g_exec = reinterpret_cast<pfn_exec>(reinterpret_cast<void (*)()>(
            ::GetProcAddress(g_lib, "WmiExecuteMethodW")));
        g_close = reinterpret_cast<pfn_close>(reinterpret_cast<void (*)()>(
            ::GetProcAddress(g_lib, "WmiCloseBlock")));
        if (!g_open || !g_exec || !g_close)
            g_error = "advapi32 缺少 WMI 入口";
    }

    if (g_error.empty()) {
        const ULONG rc = g_open(&kGuid, kExecute, &g_block);
        if (rc != ERROR_SUCCESS) {
            g_block = nullptr;
            g_error = std::format("WmiOpenBlock 失败 ({})，需要管理员运行且 BIOS 提供 WMBB", rc);
        }
    }

    if (!g_block) {
        if (err)
            *err = g_error;
        return false;
    }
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

bool open(std::string* err) {
    std::lock_guard lock(g_mu);
    return ensure(err);
}

void close() {
    std::lock_guard lock(g_mu);
    if (g_block && g_close)
        g_close(g_block);
    g_block = nullptr;
    g_tried = false;
    g_error.clear();
}

bool available() { return g_block != nullptr; }

bool read_fan_info(int fan, FanInfo* out) {
    if (!out || fan < 1 || fan > 2)
        return false;
    std::lock_guard lock(g_mu);
    if (!ensure(nullptr))
        return false;

    std::uint8_t buf[64] = {};
    ULONG size = sizeof(buf);
    if (!call_locked(static_cast<ULONG>(0x63 + fan - 1), 0, buf, &size) || size < 4)
        return false;

    const std::uint32_t v = static_cast<std::uint32_t>(buf[0]) |
                            (static_cast<std::uint32_t>(buf[1]) << 8) |
                            (static_cast<std::uint32_t>(buf[2]) << 16) |
                            (static_cast<std::uint32_t>(buf[3]) << 24);
    out->duty = static_cast<int>(v & 0xFF);
    const int local = static_cast<int>((v >> 8) & 0xFF);
    const int remote = static_cast<int>((v >> 16) & 0xFF);
    out->local_c = (local >= 10 && local <= 110) ? local : -1;
    out->remote_c = (remote >= 10 && remote <= 110) ? remote : -1;
    return true;
}

bool read_device(std::uint8_t* out, std::size_t size) {
    if (!out || size < 32)
        return false;
    std::lock_guard lock(g_mu);
    if (!ensure(nullptr))
        return false;
    ULONG len = static_cast<ULONG>(size);
    return call_locked(0x0C, 0, out, &len) && len >= 8;
}

bool set_duty(int d1, int d2) {
    if (d1 < 0 || d1 > 255 || d2 < 0 || d2 > 255)
        return false;
    std::lock_guard lock(g_mu);
    if (!ensure(nullptr))
        return false;
    const std::uint32_t arg = static_cast<std::uint32_t>(d1) |
                              (static_cast<std::uint32_t>(d2) << 8) |
                              (static_cast<std::uint32_t>(d2) << 16) |
                              (static_cast<std::uint32_t>(d2) << 24);
    std::uint8_t buf[64] = {};
    ULONG size = sizeof(buf);
    return call_locked(0x68, arg, buf, &size) && size >= 4;
}

bool set_auto(unsigned mask) {
    std::lock_guard lock(g_mu);
    if (!ensure(nullptr))
        return false;
    std::uint8_t buf[64] = {};
    ULONG size = sizeof(buf);
    return call_locked(0x69, mask & 0x0F, buf, &size) && size >= 4;
}

} // namespace cfc::wmi
