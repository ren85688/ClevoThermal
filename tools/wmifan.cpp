// wmifan — control Clevo fans through the BIOS WMI method interface
// (\_SB.WMI.WMBB, GUID ABBC0F6D-8EA1-11D1-00A0-C90629100000), no kernel driver.
//
// Usage (administrator):
//   wmifan.exe                 read fan 1/2 info (methods 0x63, 0x64)
//   wmifan.exe --set-auto M    method 0x69, mask bit0-3 = fan 1-4
//   wmifan.exe --set-duty A B  method 0x68, duty 0-255 for CPU/GPU (fans 3,4 = B)
//   wmifan.exe --instance NAME override the ACPI instance name
//
// Writes return a fixed method id; effectiveness must be confirmed by reading
// back (the EC needs a moment to apply the value).

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <cstdio>
#include <cstdint>
#include <cwchar>

typedef ULONG(WINAPI* pfn_open)(GUID*, ULONG, PVOID*);
typedef ULONG(WINAPI* pfn_exec)(PVOID, LPCWSTR, ULONG, ULONG, PVOID, PULONG, PVOID);
typedef ULONG(WINAPI* pfn_close)(PVOID);

static const ULONG WMIGUID_EXECUTE = 0x10;
static GUID kGuid = {0xABBC0F6D, 0x8EA1, 0x11D1,
                     {0x00, 0xA0, 0xC9, 0x06, 0x29, 0x10, 0x00, 0x00}};

static pfn_exec g_exec = nullptr;
static PVOID g_block = nullptr;
static LPCWSTR g_instance = L"ACPI\\PNP0C14\\0_0";

static bool call(ULONG method, uint32_t arg, ULONG* ret, BYTE* out, ULONG* outSize) {
    ULONG size = outSize ? *outSize : 0;
    ULONG rc = g_exec(g_block, g_instance, method, sizeof(arg), &arg, &size, out);
    if (rc != ERROR_SUCCESS) {
        std::printf("method_0x%02lX_error=%lu\n", method, rc);
        return false;
    }
    if (outSize)
        *outSize = size;
    if (ret)
        *ret = size >= 4 ? *reinterpret_cast<ULONG*>(out) : 0;
    return true;
}

static bool read_fans(const char* tag) {
    BYTE buf[512];
    ULONG n, v[2] = {0, 0};
    for (int i = 0; i < 2; i++) {
        n = sizeof(buf);
        if (!call(0x63 + i, 0, nullptr, buf, &n) || n < 4)
            return false;
        v[i] = *reinterpret_cast<ULONG*>(buf);
    }
    std::printf("%s fan1: raw=0x%08lX duty=%lu local=%lu remote=%lu\n", tag, v[0], v[0] & 0xFF,
                (v[0] >> 8) & 0xFF, (v[0] >> 16) & 0xFF);
    std::printf("%s fan2: raw=0x%08lX duty=%lu local=%lu remote=%lu\n", tag, v[1], v[1] & 0xFF,
                (v[1] >> 8) & 0xFF, (v[1] >> 16) & 0xFF);
    return true;
}

int wmain(int argc, wchar_t** argv) {
    int setAuto = -1;
    int duty[2] = {-1, -1};
    bool dev = false;
    for (int i = 1; i < argc; i++) {
        if (!wcscmp(argv[i], L"--instance") && i + 1 < argc)
            g_instance = argv[++i];
        else if (!wcscmp(argv[i], L"--dev"))
            dev = true;
        else if (!wcscmp(argv[i], L"--set-auto") && i + 1 < argc)
            setAuto = static_cast<int>(wcstol(argv[++i], nullptr, 0));
        else if (!wcscmp(argv[i], L"--set-duty") && i + 2 < argc) {
            duty[0] = _wtoi(argv[++i]);
            duty[1] = _wtoi(argv[++i]);
        } else {
            std::printf("unknown arg\n");
            return 2;
        }
    }

    HMODULE h = ::LoadLibraryW(L"advapi32.dll");
    auto open = reinterpret_cast<pfn_open>(::GetProcAddress(h, "WmiOpenBlock"));
    g_exec = reinterpret_cast<pfn_exec>(::GetProcAddress(h, "WmiExecuteMethodW"));
    auto close = reinterpret_cast<pfn_close>(::GetProcAddress(h, "WmiCloseBlock"));
    if (!open || !g_exec || !close) {
        std::printf("advapi32 WMI entry points missing\n");
        return 2;
    }

    ULONG rc = open(&kGuid, WMIGUID_EXECUTE, &g_block);
    if (rc != ERROR_SUCCESS) {
        std::printf("WmiOpenBlock failed: %lu\n", rc);
        return 2;
    }
    std::wprintf(L"instance: %s\n", g_instance);

    bool ok = read_fans("before");

    if (ok && dev) {
        BYTE buf[512];
        ULONG n = sizeof(buf);
        if (!call(0x0C, 0, nullptr, buf, &n)) {
            ok = false;
        } else {
            std::printf("dev: out_size=%lu\n", n);
            for (ULONG i = 0; i < (n < 32 ? n : 32); i++)
                std::printf("%02X%s", buf[i], (i % 16 == 15) ? "\n" : " ");
            std::printf("\n");
        }
    }

    if (ok && setAuto >= 0) {
        BYTE buf[64];
        ULONG n = sizeof(buf), ret = 0;
        if (!call(0x69, static_cast<uint32_t>(setAuto), &ret, buf, &n))
            ok = false;
        else
            std::printf("set_auto mask=0x%X ret=0x%lX\n", setAuto, ret);
    }
    if (ok && duty[0] >= 0) {
        uint32_t arg = static_cast<uint32_t>(duty[0]) | (static_cast<uint32_t>(duty[1]) << 8) |
                       (static_cast<uint32_t>(duty[1]) << 16) |
                       (static_cast<uint32_t>(duty[1]) << 24);
        BYTE buf[64];
        ULONG n = sizeof(buf), ret = 0;
        if (!call(0x68, arg, &ret, buf, &n))
            ok = false;
        else
            std::printf("set_duty arg=0x%08X ret=0x%lX\n", arg, ret);
    }

    if (ok && (setAuto >= 0 || duty[0] >= 0)) {
        ::Sleep(2000);
        ok = read_fans("after");
    }

    close(g_block);
    return ok ? 0 : 1;
}
