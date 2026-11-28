#include "ec.hpp"

#include "log.hpp"

#include <windows.h>
#include <setupapi.h>

#include <cstdint>
#include <cstring>
#include <string>
#include <vector>

namespace cfc {
namespace {
// ---------------------------------------------------------------------------
// Hybrid backend: RPM through the official DCHU _DSM (AcpiBridge), duty through
// PawnIO + LpcACPIEC. Temperatures are not read here at all; sensors_win.cpp
// uses MSR/NVML for those.
// ---------------------------------------------------------------------------

using pfn_open = HRESULT(STDAPICALLTYPE*)(PHANDLE);
using pfn_load = HRESULT(STDAPICALLTYPE*)(HANDLE, const UCHAR*, SIZE_T);
using pfn_exec = HRESULT(STDAPICALLTYPE*)(HANDLE, PCSTR, const ULONG64*, SIZE_T, PULONG64,
                                          SIZE_T, PSIZE_T);
using pfn_close = HRESULT(STDAPICALLTYPE*)(HANDLE);

constexpr GUID kBridgeGuid = {0x86994c74, 0xad43, 0x4812,
                              {0xb7, 0xe7, 0x0c, 0x42, 0x0b, 0x5c, 0x5f, 0xd7}};
constexpr GUID kDchuUuid = {0x93f224e4, 0xfbdc, 0x4bbf,
                            {0xad, 0xd6, 0xdb, 0x71, 0xbd, 0xc0, 0xaf, 0xad}};

std::wstring exe_dir_w() {
    wchar_t buf[MAX_PATH] = {};
    ::GetModuleFileNameW(nullptr, buf, MAX_PATH);
    std::wstring p(buf);
    const auto pos = p.find_last_of(L"\\/");
    return pos == std::wstring::npos ? L"." : p.substr(0, pos);
}

HANDLE open_bridge() {
    HDEVINFO info = ::SetupDiGetClassDevsW(&kBridgeGuid, nullptr, nullptr,
                                           DIGCF_DEVICEINTERFACE | DIGCF_PRESENT);
    if (info == INVALID_HANDLE_VALUE)
        return INVALID_HANDLE_VALUE;

    SP_DEVICE_INTERFACE_DATA iface{};
    iface.cbSize = sizeof(iface);
    if (!::SetupDiEnumDeviceInterfaces(info, nullptr, &kBridgeGuid, 0, &iface)) {
        ::SetupDiDestroyDeviceInfoList(info);
        return INVALID_HANDLE_VALUE;
    }

    DWORD needed = 0;
    ::SetupDiGetDeviceInterfaceDetailW(info, &iface, nullptr, 0, &needed, nullptr);
    std::vector<unsigned char> detail(needed);
    auto* d = reinterpret_cast<PSP_DEVICE_INTERFACE_DETAIL_DATA_W>(detail.data());
    d->cbSize = sizeof(SP_DEVICE_INTERFACE_DETAIL_DATA_W);
    if (!::SetupDiGetDeviceInterfaceDetailW(info, &iface, d, needed, nullptr, nullptr)) {
        ::SetupDiDestroyDeviceInfoList(info);
        return INVALID_HANDLE_VALUE;
    }
    const std::wstring path = d->DevicePath;
    ::SetupDiDestroyDeviceInfoList(info);

    return ::CreateFileW(path.c_str(), GENERIC_READ | GENERIC_WRITE,
                         FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING,
                         FILE_ATTRIBUTE_NORMAL, nullptr);
}

bool dsm_live(HANDLE dev, std::vector<unsigned char>& out) {
    if (dev == INVALID_HANDLE_VALUE)
        return false;
    constexpr DWORD kIn = 0x420;
    constexpr DWORD kOut = 0x40c;
    std::vector<unsigned char> in(kIn, 0);
    std::memcpy(in.data(), &kDchuUuid, sizeof(GUID));
    unsigned long revision = 0;
    std::memcpy(in.data() + 0x10, &revision, 4);
    unsigned long method = 0x4d53445f; // "_DSM"
    std::memcpy(in.data() + 0x14, &method, 4);
    unsigned long fn = 12;
    std::memcpy(in.data() + 0x18, &fn, 4);

    out.assign(kOut, 0);
    DWORD returned = 0;
    if (!::DeviceIoControl(dev, 0x322400, in.data(), kIn, out.data(), kOut, &returned,
                           nullptr))
        return false;
    out.resize(returned);
    return out.size() >= 20;
}

class HybridEc final : public IEc {
public:
    bool init(std::string* err) override {
        if (inited_)
            return true;

        lib_ = ::LoadLibraryW(L"C:\\Program Files\\PawnIO\\PawnIOLib.dll");
        if (!lib_) {
            if (err)
                *err = "PawnIOLib.dll 未安装（需要 PawnIO）";
            return false;
        }
        open_ = reinterpret_cast<pfn_open>(::GetProcAddress(lib_, "pawnio_open"));
        load_ = reinterpret_cast<pfn_load>(::GetProcAddress(lib_, "pawnio_load"));
        exec_ = reinterpret_cast<pfn_exec>(::GetProcAddress(lib_, "pawnio_execute"));
        close_ = reinterpret_cast<pfn_close>(::GetProcAddress(lib_, "pawnio_close"));
        if (!open_ || !load_ || !exec_ || !close_) {
            if (err)
                *err = "PawnIOLib 导出缺失";
            return false;
        }

        const HRESULT hr = open_(&pawn_);
        if (FAILED(hr)) {
            if (err)
                *err = "pawnio_open 失败，请用管理员运行";
            return false;
        }

        const std::wstring dir = exe_dir_w();
        const std::wstring candidates[] = {
            dir + L"\\LpcACPIEC.bin",
            L"C:\\Program Files\\PawnIO\\LpcACPIEC.bin",
            L"C:\\Program Files\\PawnIO\\modules\\LpcACPIEC.bin",
            L"C:\\Users\\Ren\\Documents\\deepseek-harness\\default-workspace\\clevo\\pawnio\\release_0_2_11\\LpcACPIEC.bin",
        };
        std::vector<UCHAR> blob;
        for (const auto& p : candidates) {
            HANDLE f = ::CreateFileW(p.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr,
                                     OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
            if (f == INVALID_HANDLE_VALUE)
                continue;
            const DWORD sz = ::GetFileSize(f, nullptr);
            blob.resize(sz);
            DWORD got = 0;
            ::ReadFile(f, blob.data(), sz, &got, nullptr);
            ::CloseHandle(f);
            break;
        }
        if (blob.empty()) {
            if (err)
                *err = "LpcACPIEC.bin 未找到";
            return false;
        }
        if (FAILED(load_(pawn_, blob.data(), blob.size()))) {
            if (err)
                *err = "LpcACPIEC.bin 加载失败";
            return false;
        }

        bridge_ = open_bridge();
        if (bridge_ == INVALID_HANDLE_VALUE)
            log("DCHU AcpiBridge 不可用，RPM 读取会失败");
        else
            log("hybrid EC: PawnIO duty + DCHU _DSM RPM");

        // 0x99 manual duty only takes effect in the EC's Custom fan mode.
        // Without this, a fresh boot stays in Auto and every 0x99 write is
        // ignored (high temperature, still 0 RPM).
        HMODULE dchu = ::LoadLibraryW(L"C:\\Program Files (x86)\\ControlCenter\\InsydeDCHU.dll");
        if (dchu) {
            using set_fn = int(__cdecl*)(int, unsigned char*, int);
            auto set_data = reinterpret_cast<set_fn>(::GetProcAddress(dchu, "SetDCHU_Data"));
            if (set_data) {
                unsigned char custom[4] = {6, 0, 0, 1}; // FanMode 6 = Custom
                const int r = set_data(121, custom, 4);
                logf("DCHU fan mode -> custom (ret={})", r);
            }
        } else {
            log("InsydeDCHU.dll 不可用，无法切 Custom 模式");
        }

        inited_ = true;
        return true;
    }

    int set_speed(int fan, int percent) override {
        if (fan != 1 && fan != 2)
            return -1;
        if (percent < 0 || percent > 100)
            return -1;
        std::lock_guard lock(mu_);

        // Strictly follow the curve: no auto handoff, no minimum-duty clamp.
        // If the curve asks for a duty below the fan's start threshold, the fan
        // simply stops until the curve rises again.
        const auto duty = static_cast<std::uint8_t>(percent * 255 / 100);
        if (!write_duty(fan, duty)) {
            note_failure("set duty");
            return -1;
        }
        note_success();
        return 0;
    }

    int set_auto(int fan) override {
        if (fan != 1 && fan != 2)
            return -1;
        std::lock_guard lock(mu_);
        if (!release_fan(fan)) {
            note_failure("release");
            return -1;
        }
        note_success();
        return 0;
    }

    int rpm(int fan) override {
        if (fan != 1 && fan != 2)
            return -1;
        std::lock_guard lock(mu_);
        std::vector<unsigned char> out;
        if (!dsm_live(bridge_, out)) {
            note_failure("rpm dsm");
            return -1;
        }
        // ACPI_EVAL_OUTPUT_BUFFER header is 16 bytes; PK0C payload starts at +16.
        const size_t base = 16;
        const size_t off = base + (fan == 1 ? 2 : 4);
        if (out.size() < off + 2) {
            note_failure("rpm short");
            return -1;
        }
        const unsigned raw = (static_cast<unsigned>(out[off]) << 8) | out[off + 1];
        note_success();
        // GetCpuFanRpm in ClevoEcInfo.dll returns this 16-bit EC value directly;
        // there is no tach division on this firmware.
        return static_cast<int>(raw);
    }

    const char* backend() const override { return "PawnIO-DCHU"; }

private:
    HRESULT pio_read(int port, ULONG64* val) {
        ULONG64 in[1] = {static_cast<ULONG64>(port)};
        ULONG64 out[1] = {0};
        SIZE_T ret = 0;
        const HRESULT hr = exec_(pawn_, "ioctl_pio_read", in, 1, out, 1, &ret);
        if (val)
            *val = out[0];
        return hr;
    }

    HRESULT pio_write(int port, int value) {
        ULONG64 in[2] = {static_cast<ULONG64>(port), static_cast<ULONG64>(value)};
        ULONG64 out[1] = {0};
        SIZE_T ret = 0;
        return exec_(pawn_, "ioctl_pio_write", in, 2, out, 0, &ret);
    }

    bool wait_ibf() {
        for (int i = 0; i < 300; i++) {
            ULONG64 s = 0;
            if (FAILED(pio_read(0x66, &s)))
                return false;
            if ((s & 2) == 0)
                return true;
            Sleep(1);
        }
        return false;
    }

    bool write_duty(int fan, int duty) {
        if (!wait_ibf())
            return false;
        if (FAILED(pio_write(0x66, 0x99)))
            return false;
        if (!wait_ibf())
            return false;
        if (FAILED(pio_write(0x62, fan)))
            return false;
        if (!wait_ibf())
            return false;
        if (FAILED(pio_write(0x62, duty)))
            return false;
        return wait_ibf();
    }

    bool release_fan(int fan) {
        // This EC firmware takes 0x99, <fan>, 0xFF as "auto". The vendor DLL
        // writes 0xFF first, but on this machine that sequence pins the fan at
        // 100% instead of releasing it.
        if (!wait_ibf())
            return false;
        if (FAILED(pio_write(0x66, 0x99)))
            return false;
        if (!wait_ibf())
            return false;
        if (FAILED(pio_write(0x62, fan)))
            return false;
        if (!wait_ibf())
            return false;
        if (FAILED(pio_write(0x62, 0xFF)))
            return false;
        return wait_ibf();
    }

    void note_failure(const char* what) {
        if (!degraded_) {
            degraded_ = true;
            errorf("EC transaction failed ({}); retrying on the next cycle", what);
        }
    }

    void note_success() {
        if (degraded_) {
            degraded_ = false;
            log("EC responding again");
        }
    }

    HMODULE lib_ = nullptr;
    HANDLE pawn_ = nullptr;
    HANDLE bridge_ = INVALID_HANDLE_VALUE;
    pfn_open open_ = nullptr;
    pfn_load load_ = nullptr;
    pfn_exec exec_ = nullptr;
    pfn_close close_ = nullptr;
    std::mutex mu_;
    bool inited_ = false;
    bool degraded_ = false;
};

class SimEc final : public IEc {
public:
    bool init(std::string*) override { return true; }

    int set_speed(int fan, int percent) override {
        if (fan != 1 && fan != 2)
            return -1;
        std::lock_guard lock(mu_);
        speed_[fan - 1] = percent;
        auto_[fan - 1] = false;
        return 0;
    }

    int set_auto(int fan) override {
        if (fan != 1 && fan != 2)
            return -1;
        std::lock_guard lock(mu_);
        auto_[fan - 1] = true;
        return 0;
    }

    int rpm(int fan) override {
        std::lock_guard lock(mu_);
        // A plausible tachometer: fans stall below ~10% duty.
        const int speed = auto_[fan - 1] ? 20 : speed_[fan - 1];
        return speed < 10 ? 0 : speed * 38;
    }

    const char* backend() const override { return "simulation"; }

private:
    std::mutex mu_;
    int speed_[2] = {20, 20};
    bool auto_[2] = {true, true};
};
} // namespace

std::unique_ptr<IEc> make_real_ec(const std::string& backend) {
    if (backend == "pawnio")
        return std::make_unique<HybridEc>();
    if (backend == "wmi")
        return make_wmi_ec();

    // auto: prefer the driverless WMI path, fall back to PawnIO.
    auto wmi = make_wmi_ec();
    std::string why;
    if (wmi->init(&why))
        return wmi;
    logf("WMI backend unavailable ({}); falling back to PawnIO", why);
    return std::make_unique<HybridEc>();
}
std::unique_ptr<IEc> make_sim_ec() { return std::make_unique<SimEc>(); }

} // namespace cfc
