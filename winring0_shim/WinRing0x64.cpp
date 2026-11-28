// WinRing0x64.dll -- PawnIO-backed drop-in replacement.
//
// The genuine WinRing0x64.dll loads the WinRing0 kernel driver, a well-known
// vulnerable driver that modern Windows (HVCI / Microsoft vulnerable driver
// blocklist) refuses to load. This DLL keeps the exact WinRing0 user-mode API
// surface, but implements it on top of PawnIO:
//
//   port I/O  -> PawnIO "LpcACPIEC" module, ioctl_pio_read / ioctl_pio_write
//   MSR       -> PawnIO "IntelMSR"  module, ioctl_read_msr  / ioctl_write_msr
//   PCI cfg   -> legacy 0xCF8/0xCFC through the same port I/O
//
// No WinRing0 driver, no service, no .sys file. The host application only has
// to find this DLL where it expects WinRing0x64.dll.

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <objbase.h>
#include <intrin.h>

#include <atomic>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <iterator>
#include <mutex>
#include <thread>
#include <string>
#include <vector>

namespace {

// ---------------------------------------------------------------------------
// PawnIO bindings
// ---------------------------------------------------------------------------
using pfn_open = HRESULT(STDAPICALLTYPE*)(PHANDLE);
using pfn_load = HRESULT(STDAPICALLTYPE*)(HANDLE, const UCHAR*, SIZE_T);
using pfn_exec = HRESULT(STDAPICALLTYPE*)(HANDLE, PCSTR, const ULONG64*, SIZE_T, PULONG64,
                                          SIZE_T, PSIZE_T);
using pfn_close = HRESULT(STDAPICALLTYPE*)(HANDLE);

struct PawnApi {
    HMODULE lib = nullptr;
    pfn_open open = nullptr;
    pfn_load load = nullptr;
    pfn_exec exec = nullptr;
    pfn_close close = nullptr;
};

PawnApi g_api;
HANDLE g_pio = nullptr; // LpcACPIEC module (port I/O)
HANDLE g_msr = nullptr; // IntelMSR module (MSR)
HINSTANCE g_self = nullptr;
std::mutex g_mu;
bool g_tried = false;
bool g_ready = false;
DWORD g_status = 1; // DLL_STATUS_DRIVER_NOT_FOUND
BYTE g_pci_max_bus = 255;

// ---------------------------------------------------------------------------
// small helpers
// ---------------------------------------------------------------------------
std::wstring self_dir() {
    wchar_t buf[MAX_PATH * 4] = {};
    if (!::GetModuleFileNameW(g_self, buf, static_cast<DWORD>(std::size(buf))))
        return L".";
    std::wstring p(buf);
    const auto pos = p.find_last_of(L"\\/");
    return pos == std::wstring::npos ? L"." : p.substr(0, pos);
}

void shim_log(const char* text) {
    const std::wstring path = self_dir() + L"\\pawnio_shim.log";
    HANDLE f = ::CreateFileW(path.c_str(), FILE_APPEND_DATA, FILE_SHARE_READ, nullptr,
                             OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (f == INVALID_HANDLE_VALUE)
        return;
    SYSTEMTIME st{};
    ::GetLocalTime(&st);
    char line[512];
    const int n = std::snprintf(line, sizeof(line), "%04u-%02u-%02u %02u:%02u:%02u [%s]\r\n",
                                st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond,
                                text);
    if (n > 0) {
        DWORD wrote = 0;
        ::WriteFile(f, line, static_cast<DWORD>(n), &wrote, nullptr);
    }
    ::CloseHandle(f);
}

void logf(const char* fmt, ...) {
    char buf[512];
    va_list ap;
    va_start(ap, fmt);
    std::vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    shim_log(buf);
}

// Development aid: every port access is appended to pio_trace.log when a
// "pio_trace.on" marker file sits next to the DLL.
FILE* g_trace = nullptr;
bool g_trace_tried = false;

void trace(const char* fmt, ...) {
    if (!g_trace_tried) {
        g_trace_tried = true;
        const std::wstring on = self_dir() + L"\\pio_trace.on";
        if (::GetFileAttributesW(on.c_str()) != INVALID_FILE_ATTRIBUTES) {
            FILE* f = nullptr;
            const std::wstring log = self_dir() + L"\\pio_trace.log";
            _wfopen_s(&f, log.c_str(), L"a");
            g_trace = f;
        }
    }
    if (!g_trace)
        return;
    va_list ap;
    va_start(ap, fmt);
    std::vfprintf(g_trace, fmt, ap);
    va_end(ap);
    std::fputc('\n', g_trace);
    std::fflush(g_trace);
}

std::vector<UCHAR> read_file(const std::wstring& path) {
    std::vector<UCHAR> out;
    HANDLE f = ::CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING,
                             FILE_ATTRIBUTE_NORMAL, nullptr);
    if (f == INVALID_HANDLE_VALUE)
        return out;
    LARGE_INTEGER sz{};
    if (::GetFileSizeEx(f, &sz) && sz.QuadPart > 0 && sz.QuadPart < (16 << 20)) {
        out.resize(static_cast<size_t>(sz.QuadPart));
        DWORD got = 0;
        if (!::ReadFile(f, out.data(), static_cast<DWORD>(out.size()), &got, nullptr) ||
            got != out.size())
            out.clear();
    }
    ::CloseHandle(f);
    return out;
}

std::vector<UCHAR> find_blob(const wchar_t* name) {
    const std::wstring dir = self_dir();
    const std::wstring candidates[] = {
        dir + L"\\" + name,
        std::wstring(L"C:\\Program Files\\PawnIO\\") + name,
        std::wstring(L"C:\\Program Files\\PawnIO\\modules\\") + name,
    };
    for (const auto& p : candidates) {
        auto blob = read_file(p);
        if (!blob.empty())
            return blob;
    }
    return {};
}

HRESULT exec_locked(HANDLE h, const char* fn, const ULONG64* in, SIZE_T in_n, PULONG64 out,
                    SIZE_T out_n, PSIZE_T ret) {
    if (!h || !g_api.exec)
        return E_FAIL;
    SIZE_T dummy = 0;
    return g_api.exec(h, fn, in, in_n, out, out_n, ret ? ret : &dummy);
}

bool pio_read_byte(unsigned port, unsigned char* value) {
    ULONG64 in[1] = {static_cast<ULONG64>(port)};
    ULONG64 out[1] = {0};
    SIZE_T ret = 0;
    const HRESULT hr = exec_locked(g_pio, "ioctl_pio_read", in, 1, out, 1, &ret);
    if (FAILED(hr))
        return false;
    if (value)
        *value = static_cast<unsigned char>(out[0] & 0xFF);
    return true;
}

bool pio_write_byte(unsigned port, unsigned char value) {
    ULONG64 in[2] = {static_cast<ULONG64>(port), static_cast<ULONG64>(value)};
    return SUCCEEDED(exec_locked(g_pio, "ioctl_pio_write", in, 2, nullptr, 0, nullptr));
}

bool load_module(HANDLE* out, const wchar_t* name) {
    const auto blob = find_blob(name);
    if (blob.empty()) {
        logf("%ls not found", name);
        return false;
    }
    HANDLE h = nullptr;
    if (FAILED(g_api.open(&h))) {
        logf("pawnio_open failed (administrator required?)");
        return false;
    }
    if (FAILED(g_api.load(h, blob.data(), blob.size()))) {
        logf("pawnio_load %ls failed", name);
        g_api.close(h);
        return false;
    }
    *out = h;
    return true;
}

// ---------------------------------------------------------------------------
// Optional WMI fan backend (BIOS \_SB.WMI.WMBB) and temperature-source switch
// ---------------------------------------------------------------------------
struct ShimConfig {
    std::string ec_backend = "auto";  // auto | wmi | pawnio
    std::string temp_source = "auto"; // auto | pawnio | wmi
};

using pfn_wmi_open = ULONG(WINAPI*)(GUID*, ULONG, PVOID*);
using pfn_wmi_exec = ULONG(WINAPI*)(PVOID, LPCWSTR, ULONG, ULONG, PVOID, PULONG, PVOID);
using pfn_wmi_close = ULONG(WINAPI*)(PVOID);

constexpr ULONG kWMIGuidExecute = 0x0010;
GUID kFanGuid = {0xABBC0F6D, 0x8EA1, 0x11D1, {0x00, 0xA0, 0xC9, 0x06, 0x29, 0x10, 0x00, 0x00}};
constexpr wchar_t kFanInstance[] = L"ACPI\\PNP0C14\\0_0";

pfn_wmi_exec g_wmi_exec = nullptr;
pfn_wmi_close g_wmi_close = nullptr;
PVOID g_wmi_block = nullptr;
bool g_use_wmi = false;
bool g_temp_wmi = false;
int g_tx_state = 0;
int g_tx_fan = 0;
int g_duty[2] = {-1, -1};
int g_ec_temp_c = -1;
ULONGLONG g_ec_temp_tick = 0;
std::mutex g_wmi_mu;

std::string trim_copy(std::string s) {
    const char* ws = " \t\r\n\"'";
    const auto b = s.find_first_not_of(ws);
    if (b == std::string::npos)
        return {};
    const auto e = s.find_last_not_of(ws);
    return s.substr(b, e - b + 1);
}

ShimConfig read_config() {
    ShimConfig c;
    const auto blob = read_file(self_dir() + L"\\config.toml");
    if (blob.empty())
        return c;
    const std::string text(blob.begin(), blob.end());
    bool in_general = false;
    std::size_t pos = 0;
    while (pos < text.size()) {
        auto eol = text.find('\n', pos);
        if (eol == std::string::npos)
            eol = text.size();
        std::string line = text.substr(pos, eol - pos);
        pos = eol + 1;
        const auto hash = line.find('#');
        if (hash != std::string::npos)
            line.resize(hash);
        line = trim_copy(line);
        if (line.empty())
            continue;
        if (line.front() == '[') {
            in_general = (line == "[general]");
            continue;
        }
        if (!in_general)
            continue;
        const auto eq = line.find('=');
        if (eq == std::string::npos)
            continue;
        const std::string key = trim_copy(line.substr(0, eq));
        const std::string val = trim_copy(line.substr(eq + 1));
        if (key == "ec_backend")
            c.ec_backend = val;
        else if (key == "temp_source")
            c.temp_source = val;
    }
    return c;
}

bool wmi_call(ULONG method, std::uint32_t arg, std::uint8_t* out, ULONG* out_size) {
    std::lock_guard lock(g_wmi_mu);
    if (!g_wmi_block || !g_wmi_exec)
        return false;
    ULONG size = out_size ? *out_size : 0;
    const ULONG rc = g_wmi_exec(g_wmi_block, kFanInstance, method, sizeof(arg), &arg, &size, out);
    if (rc != ERROR_SUCCESS || size < 4)
        return false;
    if (out_size)
        *out_size = size;
    return true;
}

bool wmi_read_fan(int fan, int* duty, int* local, int* remote) {
    std::uint8_t buf[64] = {};
    ULONG size = sizeof(buf);
    if (!wmi_call(static_cast<ULONG>(0x63 + fan - 1), 0, buf, &size))
        return false;
    const unsigned v = buf[0] | (buf[1] << 8) | (buf[2] << 16) | (buf[3] << 24);
    if (duty)
        *duty = static_cast<int>(v & 0xFF);
    if (local)
        *local = static_cast<int>((v >> 8) & 0xFF);
    if (remote)
        *remote = static_cast<int>((v >> 16) & 0xFF);
    return true;
}

bool wmi_set_duty(int d1, int d2) {
    if (d1 < 0 || d1 > 255 || d2 < 0 || d2 > 255)
        return false;
    std::uint8_t buf[64] = {};
    ULONG size = sizeof(buf);
    const std::uint32_t arg = static_cast<std::uint32_t>(d1) |
                              (static_cast<std::uint32_t>(d2) << 8) |
                              (static_cast<std::uint32_t>(d2) << 16) |
                              (static_cast<std::uint32_t>(d2) << 24);
    return wmi_call(0x68, arg, buf, &size);
}

bool wmi_set_auto(unsigned mask) {
    std::uint8_t buf[64] = {};
    ULONG size = sizeof(buf);
    return wmi_call(0x69, mask & 0x0F, buf, &size);
}

bool wmi_init(std::string* err) {
    HMODULE lib = ::LoadLibraryW(L"advapi32.dll");
    if (!lib) {
        if (err)
            *err = "advapi32 missing";
        return false;
    }
    auto open = reinterpret_cast<pfn_wmi_open>(
        reinterpret_cast<void (*)()>(::GetProcAddress(lib, "WmiOpenBlock")));
    g_wmi_exec = reinterpret_cast<pfn_wmi_exec>(
        reinterpret_cast<void (*)()>(::GetProcAddress(lib, "WmiExecuteMethodW")));
    g_wmi_close = reinterpret_cast<pfn_wmi_close>(
        reinterpret_cast<void (*)()>(::GetProcAddress(lib, "WmiCloseBlock")));
    if (!open || !g_wmi_exec || !g_wmi_close) {
        if (err)
            *err = "WMI entry points missing";
        return false;
    }
    const ULONG rc = open(&kFanGuid, kWMIGuidExecute, &g_wmi_block);
    if (rc != ERROR_SUCCESS || !g_wmi_block) {
        g_wmi_block = nullptr;
        if (err)
            *err = "WmiOpenBlock failed (" + std::to_string(rc) + ")";
        return false;
    }
    return true;
}

// EC temperature through WMI fan 1; the unused field reads as 1 C and is
// filtered, the hotter of the two valid fields wins.
int ec_temp_c() {
    if (!g_use_wmi)
        return -1;
    const ULONGLONG now = ::GetTickCount64();
    if (g_ec_temp_c >= 0 && now - g_ec_temp_tick < 500)
        return g_ec_temp_c;
    int local = -1, remote = -1;
    if (!wmi_read_fan(1, nullptr, &local, &remote)) {
        g_ec_temp_c = -1;
        return -1;
    }
    int best = -1;
    if (local >= 10 && local <= 110)
        best = local;
    if (remote >= 10 && remote <= 110 && remote > best)
        best = remote;
    g_ec_temp_c = best;
    g_ec_temp_tick = now;
    return best;
}

void replay_99(int fan, int duty) {
    pio_write_byte(0x66, 0x99);
    pio_write_byte(0x62, static_cast<unsigned char>(fan));
    pio_write_byte(0x62, static_cast<unsigned char>(duty));
}

// Consumes the EC "0x99, fan, value" transaction and forwards it to WMI.
// Returns false when the byte should go to PawnIO as usual.
bool wmi_handle_write(WORD port, BYTE value) {
    if (!g_use_wmi)
        return false;
    if (port == 0x66) {
        if (value == 0x99) {
            g_tx_state = 1;
            return true;
        }
        g_tx_state = 0;
        return false;
    }
    if (port != 0x62 || g_tx_state == 0) {
        g_tx_state = 0;
        return false;
    }
    if (g_tx_state == 1) {
        g_tx_fan = value;
        g_tx_state = 2;
        return true;
    }
    g_tx_state = 0;
    const int fan = g_tx_fan;
    const int duty = value;
    if (fan < 1 || fan > 2) {
        replay_99(fan, duty);
        return true;
    }
    if (duty == 0xFF) {
        if (wmi_set_auto(1u << (fan - 1)))
            return true;
        logf("WMI set_auto failed; forwarding to PawnIO");
        replay_99(fan, duty);
        return true;
    }
    g_duty[fan - 1] = duty;
    if (wmi_set_duty(g_duty[0], g_duty[1]))
        return true;
    logf("WMI set_duty failed; forwarding to PawnIO");
    replay_99(fan, duty);
    return true;
}

// ---------------------------------------------------------------------------
// Host UI integration: backend label + context-menu entries (v2.0)
// ---------------------------------------------------------------------------
std::uintptr_t host_base() {
    return reinterpret_cast<std::uintptr_t>(::GetModuleHandleW(nullptr));
}

// std::string g_backend of the patched cfc.exe build (RVA, ASLR-independent).
constexpr std::uintptr_t kBackendStringRva = 0x16E040;

std::wstring utf8_to_wide(const char* s) {
    const int n = ::MultiByteToWideChar(CP_UTF8, 0, s, -1, nullptr, 0);
    if (n <= 0)
        return {};
    std::wstring w(static_cast<std::size_t>(n), L'\0');
    ::MultiByteToWideChar(CP_UTF8, 0, s, -1, w.data(), n);
    w.resize(static_cast<std::size_t>(n - 1));
    return w;
}

void set_backend_label(const char* text) {
    const std::uintptr_t base = host_base();
    if (!base)
        return;
    auto* obj = reinterpret_cast<std::uint8_t*>(base + kBackendStringRva);
    auto** data = reinterpret_cast<void**>(obj);
    auto* size = reinterpret_cast<std::size_t*>(obj + 8);
    auto* buf = obj + 16;
    const std::size_t n = std::strlen(text);
    if (n > 15)
        return;
    if (*data != buf)
        return; // only the SSO form the v1.0 build uses
    std::memcpy(buf, text, n);
    buf[n] = 0;
    *data = buf;
    *size = n;
}

void update_backend_label() {
    const char* backend = g_use_wmi ? "WMI" : "PawnIO";
    const char* temp = g_temp_wmi ? "EC" : "MSR";
    char text[32];
    std::snprintf(text, sizeof(text), "%s / %s", backend, temp);
    set_backend_label(text);
}

int patch_labels_in(std::uint8_t* begin, std::size_t size, const char* text) {
    const std::size_t n = std::strlen(text);
    if (n > 15)
        return 0;
    int patched = 0;
    for (std::uint8_t* p = begin; p + 24 <= begin + size; p += 8) {
        auto** data = reinterpret_cast<void**>(p);
        auto* sz = reinterpret_cast<std::size_t*>(p + 8);
        if (*data != p + 16 || *sz != 6)
            continue;
        if (std::memcmp(p + 16, "PawnIO", 6) != 0)
            continue;
        std::memcpy(p + 16, text, n);
        p[16 + n] = 0;
        *sz = n;
        patched++;
    }
    return patched;
}

// Patches the label as soon as the application has assigned its own value.
// Called from the port/MSR exports (the sensor probe runs before the app copies
// backend() into its UI state) and from the polling thread as a fallback.
void maybe_patch_label() {
    const std::uintptr_t base = host_base();
    if (!base)
        return;
    // Only writable, non-heap parts of the host image: .data and .bss of the
    // patched v1.0 build. Every std::string there holding "PawnIO" is a copy of
    // the backend label (g_backend and Engine::backend_).
    const char* backend = g_use_wmi ? "WMI" : "PawnIO";
    const char* temp = g_temp_wmi ? "EC" : "MSR";
    char text[32];
    std::snprintf(text, sizeof(text), "%s / %s", backend, temp);

    patch_labels_in(reinterpret_cast<std::uint8_t*>(base + 0x16E000), 0x2D80, text);
    const int n = patch_labels_in(reinterpret_cast<std::uint8_t*>(base + 0x1F6000), 0x0DD0, text);
    (void)n;

    static char last[32] = {};
    if (std::strcmp(last, text) != 0) {
        std::snprintf(last, sizeof(last), "%s", text);
        logf("label set to '%s'", text);
    }
}

// The app assigns g_backend("PawnIO") right after portio::init returns; wait for
// that exact value, then replace it with the label that matches the live config.
void label_thread() {
    for (int i = 0; i < 500; i++) {
        maybe_patch_label();
        ::Sleep(20);
    }
}

WNDPROC g_orig_proc = nullptr;
UINT g_exit_menu_id = 0;
std::atomic<bool> g_hooked{false};

void append_menu_items(HMENU menu) {
    const int count = ::GetMenuItemCount(menu);
    for (int i = 0; i < count; i++) {
        wchar_t text[64] = {};
        if (::GetMenuStringW(menu, i, text, 64, MF_BYPOSITION) > 0) {
            if (wcscmp(text, L"退出") == 0)
                g_exit_menu_id = ::GetMenuItemID(menu, i);
        }
    }
    ::AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
    ::AppendMenuW(menu, MF_STRING | (g_use_wmi ? MF_CHECKED : 0), 0xE001,
                  utf8_to_wide("风扇后端：WMI（无驱动）").c_str());
    ::AppendMenuW(menu, MF_STRING | (!g_use_wmi ? MF_CHECKED : 0), 0xE002,
                  utf8_to_wide("风扇后端：PawnIO").c_str());
    ::AppendMenuW(menu, MF_STRING | (g_temp_wmi ? MF_CHECKED : 0), 0xE003,
                  utf8_to_wide("温度来源：WMI（EC）").c_str());
    ::AppendMenuW(menu, MF_STRING | (!g_temp_wmi ? MF_CHECKED : 0), 0xE004,
                  utf8_to_wide("温度来源：PawnIO（MSR）").c_str());
}

using pfn_track = BOOL(WINAPI*)(HMENU, UINT, int, int, int, HWND, const RECT*);
using pfn_track_ex = BOOL(WINAPI*)(HMENU, UINT, int, int, HWND, LPTPMPARAMS);
pfn_track g_real_track = nullptr;
pfn_track_ex g_real_track_ex = nullptr;

BOOL WINAPI hook_track(HMENU menu, UINT flags, int x, int y, int reserved, HWND wnd,
                       const RECT* rect) {
    append_menu_items(menu);
    static bool logged_menu = false;
    if (!logged_menu) {
        logged_menu = true;
        logf("backend menu injected");
    }
    return g_real_track ? g_real_track(menu, flags, x, y, reserved, wnd, rect) : FALSE;
}

BOOL WINAPI hook_track_ex(HMENU menu, UINT flags, int x, int y, HWND wnd, LPTPMPARAMS params) {
    append_menu_items(menu);
    return g_real_track_ex ? g_real_track_ex(menu, flags, x, y, wnd, params) : FALSE;
}

// The tray menu is shown with TrackPopupMenu(TPM_RETURNCMD) on a menu created
// in the same call, so WM_INITMENUPOPUP never reaches our window proc. Patch the
// exe's import table instead: the wrapper adds the entries before the menu is
// displayed, and the returned id comes back as WM_COMMAND, which ui_proc sees.
void hook_user32_menu() {
    auto* base = reinterpret_cast<std::uint8_t*>(::GetModuleHandleW(nullptr));
    if (!base)
        return;
    auto* dos = reinterpret_cast<IMAGE_DOS_HEADER*>(base);
    if (dos->e_magic != IMAGE_DOS_SIGNATURE)
        return;
    auto* nt = reinterpret_cast<IMAGE_NT_HEADERS*>(base + dos->e_lfanew);
    const auto& dir = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
    if (!dir.VirtualAddress)
        return;
    auto* imp = reinterpret_cast<IMAGE_IMPORT_DESCRIPTOR*>(base + dir.VirtualAddress);
    for (; imp->Name; imp++) {
        const char* mod = reinterpret_cast<const char*>(base + imp->Name);
        if (_stricmp(mod, "user32.dll") != 0 || !imp->OriginalFirstThunk)
            continue;
        auto* thunk = reinterpret_cast<IMAGE_THUNK_DATA*>(base + imp->OriginalFirstThunk);
        auto* iat = reinterpret_cast<IMAGE_THUNK_DATA*>(base + imp->FirstThunk);
        for (; thunk->u1.AddressOfData; thunk++, iat++) {
            if (thunk->u1.Ordinal & IMAGE_ORDINAL_FLAG)
                continue;
            auto* name = reinterpret_cast<IMAGE_IMPORT_BY_NAME*>(base + thunk->u1.AddressOfData);
            const char* fn = reinterpret_cast<const char*>(name->Name);
            void* repl = nullptr;
            if (strcmp(fn, "TrackPopupMenu") == 0) {
                g_real_track = reinterpret_cast<pfn_track>(iat->u1.Function);
                repl = reinterpret_cast<void*>(&hook_track);
            } else if (strcmp(fn, "TrackPopupMenuEx") == 0) {
                g_real_track_ex = reinterpret_cast<pfn_track_ex>(iat->u1.Function);
                repl = reinterpret_cast<void*>(&hook_track_ex);
            }
            if (!repl)
                continue;
            static bool logged_iat = false;
            if (!logged_iat) {
                logged_iat = true;
                logf("IAT hook %s", fn);
            }
            DWORD old = 0;
            if (::VirtualProtect(&iat->u1.Function, sizeof(void*), PAGE_READWRITE, &old)) {
                iat->u1.Function = reinterpret_cast<ULONG_PTR>(repl);
                ::VirtualProtect(&iat->u1.Function, sizeof(void*), old, &old);
            }
        }
    }
}

void relaunch_after_exit() {
    wchar_t exe[MAX_PATH * 2] = {};
    if (!::GetModuleFileNameW(nullptr, exe, static_cast<DWORD>(std::size(exe))))
        return;
    std::wstring cmd = L"cmd.exe /c ping -n 3 127.0.0.1 >nul & start \"\" \"" + std::wstring(exe) +
                       L"\"";
    STARTUPINFOW si{};
    si.cb = sizeof(si);
    si.dwFlags = STARTF_USESHOWWINDOW;
    si.wShowWindow = SW_HIDE;
    PROCESS_INFORMATION pi{};
    std::vector<wchar_t> buf(cmd.begin(), cmd.end());
    buf.push_back(0);
    if (::CreateProcessW(nullptr, buf.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr,
                         nullptr, &si, &pi)) {
        ::CloseHandle(pi.hThread);
        ::CloseHandle(pi.hProcess);
    }
}

bool write_config_key(const char* key, const char* value) {
    const std::wstring path = self_dir() + L"\\config.toml";
    auto blob = read_file(path);
    if (blob.empty())
        return false;

    const std::string text(blob.begin(), blob.end());
    std::vector<std::string> lines;
    std::size_t pos = 0;
    while (pos <= text.size()) {
        auto eol = text.find('\n', pos);
        if (eol == std::string::npos)
            eol = text.size();
        std::string line = text.substr(pos, eol - pos);
        if (!line.empty() && line.back() == '\r')
            line.pop_back();
        lines.push_back(line);
        if (eol == text.size())
            break;
        pos = eol + 1;
    }

    const std::string want = std::string(key) + "=";
    const std::string new_line = std::string(key) + "=\"" + value + "\"";
    int general = -1;
    for (std::size_t i = 0; i < lines.size(); i++) {
        if (trim_copy(lines[i]) == "[general]") {
            general = static_cast<int>(i);
            break;
        }
    }
    if (general < 0)
        return false;

    bool replaced = false;
    std::size_t insert_at = static_cast<std::size_t>(general) + 1;
    for (std::size_t i = static_cast<std::size_t>(general) + 1; i < lines.size(); i++) {
        const std::string t = trim_copy(lines[i]);
        if (!t.empty() && t.front() == '[')
            break;
        if (t.compare(0, want.size(), want) == 0) {
            lines[i] = new_line;
            replaced = true;
            break;
        }
        insert_at = i + 1;
    }
    if (!replaced)
        lines.insert(lines.begin() + static_cast<std::ptrdiff_t>(insert_at), new_line);

    std::string out;
    for (const auto& l : lines) {
        out += l;
        out += "\r\n";
    }
    std::FILE* f = nullptr;
    _wfopen_s(&f, path.c_str(), L"wb");
    if (!f)
        return false;
    std::fwrite(out.data(), 1, out.size(), f);
    std::fclose(f);
    return true;
}

void handle_backend_menu(UINT id, HWND hwnd) {
    const char* key = nullptr;
    const char* value = nullptr;
    switch (id) {
    case 0xE001: key = "ec_backend"; value = "wmi"; break;
    case 0xE002: key = "ec_backend"; value = "pawnio"; break;
    case 0xE003: key = "temp_source"; value = "wmi"; break;
    case 0xE004: key = "temp_source"; value = "pawnio"; break;
    default: return;
    }
    write_config_key(key, value);
    relaunch_after_exit();
    if (g_exit_menu_id) {
        ::PostMessageW(hwnd, WM_COMMAND, g_exit_menu_id, 0);
    } else {
        DWORD pid = 0;
        const DWORD tid = ::GetWindowThreadProcessId(hwnd, &pid);
        ::PostThreadMessageW(tid, WM_QUIT, 0, 0);
    }
}

LRESULT CALLBACK ui_proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    if (msg == WM_COMMAND && LOWORD(wp) >= 0xE001 && LOWORD(wp) <= 0xE004) {
        handle_backend_menu(LOWORD(wp), hwnd);
        return 0;
    }
    return ::CallWindowProcW(g_orig_proc, hwnd, msg, wp, lp);
}

void hook_thread() {
    for (int i = 0; i < 600; i++) {
        HWND h = ::FindWindowW(L"CfcMainWnd", nullptr);
        if (h) {
            DWORD pid = 0;
            ::GetWindowThreadProcessId(h, &pid);
            if (pid == ::GetCurrentProcessId() && !g_hooked.exchange(true)) {
                g_orig_proc = reinterpret_cast<WNDPROC>(
                    ::SetWindowLongPtrW(h, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(ui_proc)));
                logf("UI hook installed (backend menu)");
            }
            return;
        }
        ::Sleep(100);
    }
}

void setup_backends() {
    const ShimConfig cfg = read_config();
    g_temp_wmi = (cfg.temp_source == "wmi" || cfg.temp_source == "ec");
    if (cfg.ec_backend != "pawnio") {
        std::string err;
        if (wmi_init(&err)) {
            int d1 = -1, d2 = -1, l = -1, r = -1;
            if (wmi_read_fan(1, &d1, &l, &r) && wmi_read_fan(2, &d2, &l, &r)) {
                g_duty[0] = d1;
                g_duty[1] = d2;
                g_use_wmi = true;
                logf("WMI fan backend active (duty via BIOS WMBB)");
            } else {
                logf("WMI read probe failed; duty stays on PawnIO");
            }
        } else {
            logf("WMI unavailable (%s); duty stays on PawnIO", err.c_str());
        }
    }
    if (g_temp_wmi)
        logf("temperature source: EC via WMI");

    hook_user32_menu();
    std::thread(label_thread).detach();
    std::thread(hook_thread).detach();
}

bool ensure_init() {
    std::lock_guard lock(g_mu);
    if (g_tried)
        return g_ready;
    g_tried = true;

    const std::wstring dir = self_dir();
    const std::wstring libs[] = {
        L"C:\\Program Files\\PawnIO\\PawnIOLib.dll",
        dir + L"\\PawnIOLib.dll",
    };
    for (const auto& p : libs) {
        g_api.lib = ::LoadLibraryW(p.c_str());
        if (g_api.lib)
            break;
    }
    if (!g_api.lib) {
        g_status = 1; // driver not found
        logf("PawnIOLib.dll not found; install PawnIO");
        return false;
    }
    g_api.open = reinterpret_cast<pfn_open>(::GetProcAddress(g_api.lib, "pawnio_open"));
    g_api.load = reinterpret_cast<pfn_load>(::GetProcAddress(g_api.lib, "pawnio_load"));
    g_api.exec = reinterpret_cast<pfn_exec>(::GetProcAddress(g_api.lib, "pawnio_execute"));
    g_api.close = reinterpret_cast<pfn_close>(::GetProcAddress(g_api.lib, "pawnio_close"));
    if (!g_api.open || !g_api.load || !g_api.exec || !g_api.close) {
        g_status = 2; // invalid
        logf("PawnIOLib exports missing");
        return false;
    }

    if (!load_module(&g_pio, L"LpcACPIEC.bin")) {
        g_status = 4; // not supported
        return false;
    }
    // MSR is optional: without IntelMSR.bin the app still gets port I/O, it just
    // loses temperature/power sensors.
    if (!load_module(&g_msr, L"IntelMSR.bin"))
        g_msr = nullptr;

    g_ready = true;
    g_status = 0;
    setup_backends();
    logf("PawnIO shim ready (LpcACPIEC%s)", g_msr ? " + IntelMSR" : " only");
    return true;
}

void teardown() {
    std::lock_guard lock(g_mu);
    if (g_msr) {
        g_api.close(g_msr);
        g_msr = nullptr;
    }
    if (g_pio) {
        g_api.close(g_pio);
        g_pio = nullptr;
    }
    if (g_api.lib) {
        ::FreeLibrary(g_api.lib);
        g_api.lib = nullptr;
    }
    g_tried = false;
    g_ready = false;
    g_status = 1;
}

// PCI config space through the legacy 0xCF8/0xCFC pair.
DWORD pci_addr(DWORD pci_address, BYTE reg) {
    return 0x80000000u | ((pci_address & 0xFFFF) << 8) | (reg & 0xFC);
}

} // namespace

// ===========================================================================
// WinRing0 API
// ===========================================================================
extern "C" {

__declspec(dllexport) BOOL WINAPI InitializeOls(void) { return ensure_init() ? TRUE : FALSE; }

__declspec(dllexport) void WINAPI DeinitializeOls(void) { teardown(); }

__declspec(dllexport) DWORD WINAPI GetDllStatus(void) {
    if (!g_tried)
        ensure_init();
    return g_status;
}

__declspec(dllexport) DWORD WINAPI GetDllVersion(void) { return 0x00010002; }

__declspec(dllexport) DWORD WINAPI GetDriverVersion(void) { return 0x00010002; }

__declspec(dllexport) BYTE WINAPI GetDriverType(void) { return g_ready ? 1 : 0; }

__declspec(dllexport) BOOL WINAPI IsCpuid(void) { return TRUE; }

__declspec(dllexport) BOOL WINAPI IsMsr(void) { return g_msr ? TRUE : FALSE; }

__declspec(dllexport) BOOL WINAPI IsTsc(void) { return TRUE; }

__declspec(dllexport) BOOL WINAPI Rdmsr(DWORD index, PDWORD eax, PDWORD edx) {
    if (!ensure_init())
        return FALSE;
    std::lock_guard lock(g_mu);
    maybe_patch_label();

    // temp_source=wmi: answer the thermal MSRs from the EC temperature so the
    // application's existing curve code uses EC values without any MSR access.
    if (g_temp_wmi) {
        if (index == 0x1B1 || index == 0x19C) {
            const int t = ec_temp_c();
            if (t >= 0) {
                int margin = 100 - t;
                if (margin < 0)
                    margin = 0;
                if (margin > 127)
                    margin = 127;
                if (eax)
                    *eax = 0x80000000u | (static_cast<DWORD>(margin) << 16);
                if (edx)
                    *edx = 0;
                static int shown = 0;
                if (shown < 2) {
                    shown++;
                    logf("Rdmsr 0x%X answered from EC (temp %d C, margin %d)", index, t, margin);
                }
                return TRUE;
            }
        } else if (index == 0x1A2) {
            if (eax)
                *eax = 100u << 16;
            if (edx)
                *edx = 0;
            return TRUE;
        }
    }

    if (!g_msr)
        return FALSE;
    ULONG64 in[1] = {static_cast<ULONG64>(index)};
    ULONG64 out[1] = {0};
    SIZE_T ret = 0;
    if (FAILED(exec_locked(g_msr, "ioctl_read_msr", in, 1, out, 1, &ret)))
        return FALSE;
    if (eax)
        *eax = static_cast<DWORD>(out[0] & 0xFFFFFFFFu);
    if (edx)
        *edx = static_cast<DWORD>(out[0] >> 32);
    return TRUE;
}

__declspec(dllexport) BOOL WINAPI Wrmsr(DWORD index, DWORD eax, DWORD edx) {
    if (!ensure_init() || !g_msr)
        return FALSE;
    std::lock_guard lock(g_mu);
    ULONG64 in[2] = {static_cast<ULONG64>(index),
                     (static_cast<ULONG64>(edx) << 32) | static_cast<ULONG64>(eax)};
    return SUCCEEDED(exec_locked(g_msr, "ioctl_write_msr", in, 2, nullptr, 0, nullptr));
}

__declspec(dllexport) BYTE WINAPI ReadIoPortByte(WORD port) {
    unsigned char v = 0;
    trace("R %02X", port);
    if (!ensure_init())
        return 0;
    std::lock_guard lock(g_mu);
    maybe_patch_label();
    return pio_read_byte(port, &v) ? v : 0;
}

__declspec(dllexport) WORD WINAPI ReadIoPortWord(WORD port) {
    if (!ensure_init())
        return 0;
    std::lock_guard lock(g_mu);
    unsigned lo = 0, hi = 0;
    if (!pio_read_byte(port, reinterpret_cast<unsigned char*>(&lo)) ||
        !pio_read_byte(port + 1, reinterpret_cast<unsigned char*>(&hi)))
        return 0;
    return static_cast<WORD>(lo | (hi << 8));
}

__declspec(dllexport) DWORD WINAPI ReadIoPortDword(WORD port) {
    if (!ensure_init())
        return 0;
    std::lock_guard lock(g_mu);
    DWORD v = 0;
    for (int i = 0; i < 4; i++) {
        unsigned char b = 0;
        if (!pio_read_byte(port + i, &b))
            return 0;
        v |= static_cast<DWORD>(b) << (8 * i);
    }
    return v;
}

__declspec(dllexport) BOOL WINAPI ReadIoPortByteEx(WORD port, PBYTE value) {
    unsigned char v = 0;
    if (!ensure_init())
        return FALSE;
    std::lock_guard lock(g_mu);
    if (!pio_read_byte(port, &v))
        return FALSE;
    if (value)
        *value = v;
    return TRUE;
}

__declspec(dllexport) BOOL WINAPI ReadIoPortWordEx(WORD port, PWORD value) {
    const WORD v = ReadIoPortWord(port);
    if (value)
        *value = v;
    return g_ready ? TRUE : FALSE;
}

__declspec(dllexport) BOOL WINAPI ReadIoPortDwordEx(WORD port, PDWORD value) {
    const DWORD v = ReadIoPortDword(port);
    if (value)
        *value = v;
    return g_ready ? TRUE : FALSE;
}

__declspec(dllexport) void WINAPI WriteIoPortByte(WORD port, BYTE value) {
    trace("W %02X %02X", port, value);
    if (!ensure_init())
        return;
    std::lock_guard lock(g_mu);
    maybe_patch_label();
    if (wmi_handle_write(port, value))
        return;
    pio_write_byte(port, value);
}

__declspec(dllexport) BOOL WINAPI WriteIoPortByteEx(WORD port, BYTE value) {
    trace("W %02X %02X", port, value);
    if (!ensure_init())
        return FALSE;
    std::lock_guard lock(g_mu);
    if (wmi_handle_write(port, value))
        return TRUE;
    return pio_write_byte(port, value) ? TRUE : FALSE;
}

__declspec(dllexport) void WINAPI WriteIoPortWord(WORD port, WORD value) {
    if (!ensure_init())
        return;
    std::lock_guard lock(g_mu);
    pio_write_byte(port, static_cast<unsigned char>(value & 0xFF));
    pio_write_byte(port + 1, static_cast<unsigned char>(value >> 8));
}

__declspec(dllexport) BOOL WINAPI WriteIoPortWordEx(WORD port, WORD value) {
    WriteIoPortWord(port, value);
    return g_ready ? TRUE : FALSE;
}

__declspec(dllexport) void WINAPI WriteIoPortDword(WORD port, DWORD value) {
    if (!ensure_init())
        return;
    std::lock_guard lock(g_mu);
    for (int i = 0; i < 4; i++)
        pio_write_byte(port + i, static_cast<unsigned char>((value >> (8 * i)) & 0xFF));
}

__declspec(dllexport) BOOL WINAPI WriteIoPortDwordEx(WORD port, DWORD value) {
    WriteIoPortDword(port, value);
    return g_ready ? TRUE : FALSE;
}

// ---- PCI config (legacy mechanism, not used by cfc but kept for parity) ----
__declspec(dllexport) DWORD WINAPI ReadPciConfigDwordEx(DWORD pci_address, DWORD reg,
                                                        PDWORD value);
__declspec(dllexport) void WINAPI WritePciConfigDwordEx(DWORD pci_address, DWORD reg, DWORD value);

__declspec(dllexport) BYTE WINAPI ReadPciConfigByte(DWORD pci_address, BYTE reg) {
    DWORD v = 0;
    ReadPciConfigDwordEx(pci_address, reg & 0xFC, &v);
    return static_cast<BYTE>((v >> (8 * (reg & 3))) & 0xFF);
}

__declspec(dllexport) BYTE WINAPI ReadPciConfigByteEx(DWORD pci_address, DWORD reg) {
    return ReadPciConfigByte(pci_address, static_cast<BYTE>(reg));
}

__declspec(dllexport) WORD WINAPI ReadPciConfigWord(DWORD pci_address, BYTE reg) {
    DWORD v = 0;
    ReadPciConfigDwordEx(pci_address, reg & 0xFC, &v);
    return static_cast<WORD>((v >> (8 * (reg & 2))) & 0xFFFF);
}

__declspec(dllexport) WORD WINAPI ReadPciConfigWordEx(DWORD pci_address, DWORD reg) {
    return ReadPciConfigWord(pci_address, static_cast<BYTE>(reg));
}

__declspec(dllexport) DWORD WINAPI ReadPciConfigDword(DWORD pci_address, BYTE reg) {
    DWORD v = 0;
    ReadPciConfigDwordEx(pci_address, reg, &v);
    return v;
}

__declspec(dllexport) DWORD WINAPI ReadPciConfigDwordEx(DWORD pci_address, DWORD reg, PDWORD value) {
    if (value)
        *value = 0;
    if (!ensure_init())
        return FALSE;
    std::lock_guard lock(g_mu);
    const DWORD addr = pci_addr(pci_address, static_cast<BYTE>(reg));
    unsigned char b[4];
    if (!pio_write_byte(0xCF8, static_cast<unsigned char>(addr & 0xFF)) ||
        !pio_write_byte(0xCF9, static_cast<unsigned char>((addr >> 8) & 0xFF)) ||
        !pio_write_byte(0xCFA, static_cast<unsigned char>((addr >> 16) & 0xFF)) ||
        !pio_write_byte(0xCFB, static_cast<unsigned char>((addr >> 24) & 0xFF)))
        return FALSE;
    DWORD v = 0;
    for (int i = 0; i < 4; i++) {
        if (!pio_read_byte(0xCFC + i, &b[i]))
            return FALSE;
        v |= static_cast<DWORD>(b[i]) << (8 * i);
    }
    if (value)
        *value = v;
    return TRUE;
}

__declspec(dllexport) void WINAPI WritePciConfigByte(DWORD pci_address, BYTE reg, BYTE value) {
    DWORD v = 0;
    if (!ReadPciConfigDwordEx(pci_address, reg & 0xFC, &v))
        return;
    const int shift = 8 * (reg & 3);
    v = (v & ~(0xFFu << shift)) | (static_cast<DWORD>(value) << shift);
    WritePciConfigDwordEx(pci_address, reg & 0xFC, v);
}

__declspec(dllexport) void WINAPI WritePciConfigByteEx(DWORD pci_address, DWORD reg, BYTE value) {
    WritePciConfigByte(pci_address, static_cast<BYTE>(reg), value);
}

__declspec(dllexport) void WINAPI WritePciConfigWord(DWORD pci_address, BYTE reg, WORD value) {
    DWORD v = 0;
    if (!ReadPciConfigDwordEx(pci_address, reg & 0xFC, &v))
        return;
    const int shift = 8 * (reg & 2);
    v = (v & ~(0xFFFFu << shift)) | (static_cast<DWORD>(value) << shift);
    WritePciConfigDwordEx(pci_address, reg & 0xFC, v);
}

__declspec(dllexport) void WINAPI WritePciConfigWordEx(DWORD pci_address, DWORD reg, WORD value) {
    WritePciConfigWord(pci_address, static_cast<BYTE>(reg), value);
}

__declspec(dllexport) void WINAPI WritePciConfigDword(DWORD pci_address, BYTE reg, DWORD value) {
    WritePciConfigDwordEx(pci_address, reg, value);
}

__declspec(dllexport) void WINAPI WritePciConfigDwordEx(DWORD pci_address, DWORD reg, DWORD value) {
    if (!ensure_init())
        return;
    std::lock_guard lock(g_mu);
    const DWORD addr = pci_addr(pci_address, static_cast<BYTE>(reg));
    pio_write_byte(0xCF8, static_cast<unsigned char>(addr & 0xFF));
    pio_write_byte(0xCF9, static_cast<unsigned char>((addr >> 8) & 0xFF));
    pio_write_byte(0xCFA, static_cast<unsigned char>((addr >> 16) & 0xFF));
    pio_write_byte(0xCFB, static_cast<unsigned char>((addr >> 24) & 0xFF));
    for (int i = 0; i < 4; i++)
        pio_write_byte(0xCFC + i, static_cast<unsigned char>((value >> (8 * i)) & 0xFF));
}

__declspec(dllexport) void WINAPI SetPciMaxBusIndex(BYTE max) { g_pci_max_bus = max; }

// Device lookup helpers are pure enumeration; cfc never calls them, so a
// not-found result is the honest answer.
__declspec(dllexport) DWORD WINAPI FindPciDeviceById(WORD, WORD, BYTE) { return 0xFFFFFFFF; }
__declspec(dllexport) DWORD WINAPI FindPciDeviceByClass(BYTE, BYTE, BYTE, BYTE) { return 0xFFFFFFFF; }

// ---- CPU ----------------------------------------------------------------
__declspec(dllexport) BOOL WINAPI Cpuid(DWORD index, PDWORD eax, PDWORD ebx, PDWORD ecx,
                                        PDWORD edx) {
    int regs[4] = {};
    __cpuidex(regs, static_cast<int>(index), 0);
    if (eax)
        *eax = static_cast<DWORD>(regs[0]);
    if (ebx)
        *ebx = static_cast<DWORD>(regs[1]);
    if (ecx)
        *ecx = static_cast<DWORD>(regs[2]);
    if (edx)
        *edx = static_cast<DWORD>(regs[3]);
    return TRUE;
}

__declspec(dllexport) BOOL WINAPI CpuidEx(DWORD index, DWORD sub, PDWORD eax, PDWORD ebx,
                                          PDWORD ecx, PDWORD edx) {
    int regs[4] = {};
    __cpuidex(regs, static_cast<int>(index), static_cast<int>(sub));
    if (eax)
        *eax = static_cast<DWORD>(regs[0]);
    if (ebx)
        *ebx = static_cast<DWORD>(regs[1]);
    if (ecx)
        *ecx = static_cast<DWORD>(regs[2]);
    if (edx)
        *edx = static_cast<DWORD>(regs[3]);
    return TRUE;
}

__declspec(dllexport) BOOL WINAPI CpuidTx(DWORD index, PDWORD eax, PDWORD ebx, PDWORD ecx,
                                          PDWORD edx, DWORD_PTR) {
    return Cpuid(index, eax, ebx, ecx, edx);
}

__declspec(dllexport) BOOL WINAPI CpuidPx(DWORD index, PDWORD eax, PDWORD ebx, PDWORD ecx,
                                          PDWORD edx, DWORD_PTR) {
    return Cpuid(index, eax, ebx, ecx, edx);
}

__declspec(dllexport) BOOL WINAPI Rdtsc(PDWORD eax, PDWORD edx) {
    const ULONGLONG t = __rdtsc();
    if (eax)
        *eax = static_cast<DWORD>(t & 0xFFFFFFFFu);
    if (edx)
        *edx = static_cast<DWORD>(t >> 32);
    return TRUE;
}

__declspec(dllexport) BOOL WINAPI RdtscTx(PDWORD eax, PDWORD edx, DWORD_PTR) {
    return Rdtsc(eax, edx);
}

__declspec(dllexport) BOOL WINAPI RdtscPx(PDWORD eax, PDWORD edx, DWORD_PTR) {
    return Rdtsc(eax, edx);
}

__declspec(dllexport) BOOL WINAPI Rdpmc(DWORD, PDWORD, PDWORD) { return FALSE; }
__declspec(dllexport) BOOL WINAPI RdpmcTx(DWORD, PDWORD, PDWORD, DWORD_PTR) { return FALSE; }
__declspec(dllexport) BOOL WINAPI RdpmcPx(DWORD, PDWORD, PDWORD, DWORD_PTR) { return FALSE; }

__declspec(dllexport) BOOL WINAPI RdmsrTx(DWORD index, PDWORD eax, PDWORD edx, DWORD_PTR) {
    return Rdmsr(index, eax, edx);
}

__declspec(dllexport) BOOL WINAPI RdmsrPx(DWORD index, PDWORD eax, PDWORD edx, DWORD_PTR) {
    return Rdmsr(index, eax, edx);
}

__declspec(dllexport) BOOL WINAPI WrmsrTx(DWORD index, DWORD eax, DWORD edx, DWORD_PTR) {
    return Wrmsr(index, eax, edx);
}

__declspec(dllexport) BOOL WINAPI WrmsrPx(DWORD index, DWORD eax, DWORD edx, DWORD_PTR) {
    return Wrmsr(index, eax, edx);
}

__declspec(dllexport) BOOL WINAPI Hlt(void) {
    ::Sleep(1);
    return TRUE;
}

__declspec(dllexport) BOOL WINAPI HltTx(DWORD_PTR) { return Hlt(); }
__declspec(dllexport) BOOL WINAPI HltPx(DWORD_PTR) { return Hlt(); }

// ---- physical memory: no PawnIO module shipped for this ------------------
__declspec(dllexport) BOOL WINAPI GetPhysLong(DWORD, PDWORD) { return FALSE; }
__declspec(dllexport) BOOL WINAPI SetPhysLong(DWORD, DWORD) { return FALSE; }

} // extern "C"

BOOL WINAPI DllMain(HINSTANCE inst, DWORD reason, LPVOID) {
    if (reason == DLL_PROCESS_ATTACH) {
        g_self = inst;
        ::DisableThreadLibraryCalls(inst);
    } else if (reason == DLL_PROCESS_DETACH) {
        teardown();
    }
    return TRUE;
}
