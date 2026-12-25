#include "ec.hpp"
#include "ec_timeout.hpp"

#include "log.hpp"
#include "win_dll.hpp"

#include <windows.h>
#include <setupapi.h>

#include <array>
#include <atomic>
#include <chrono>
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
// InsydeDCHU.dll: SetDCHU_Data(id, data, size) writes data item `id`;
// GetDCHU_Data_Buffer(id, out) copies the stored item into `out` (no size
// parameter, so callers must supply a buffer large enough for that item).
// Both return 0 when the item was not found or the internal store failed.
using pfn_dchu_set = int(__cdecl*)(int, unsigned char*, int);
using pfn_dchu_get = int(__cdecl*)(int, unsigned char*);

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
    // A failed size query can leave `needed` at 0; an empty buffer would make
    // the cbSize store below write through a null pointer.
    if (needed < sizeof(SP_DEVICE_INTERFACE_DETAIL_DATA_W)) {
        ::SetupDiDestroyDeviceInfoList(info);
        return INVALID_HANDLE_VALUE;
    }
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

constexpr DWORD kDsmInSize = 0x420;
constexpr DWORD kDsmOutSize = 0x40c;

bool dsm_live(HANDLE dev, std::array<unsigned char, kDsmOutSize>& out, DWORD* out_len) {
    if (dev == INVALID_HANDLE_VALUE || dev == nullptr)
        return false;
    std::array<unsigned char, kDsmInSize> in{};
    std::memcpy(in.data(), &kDchuUuid, sizeof(GUID));
    unsigned long revision = 0;
    std::memcpy(in.data() + 0x10, &revision, 4);
    unsigned long method = 0x4d53445f; // "_DSM"
    std::memcpy(in.data() + 0x14, &method, 4);
    unsigned long fn = 12;
    std::memcpy(in.data() + 0x18, &fn, 4);

    DWORD returned = 0;
    if (!::DeviceIoControl(dev, 0x322400, in.data(), kDsmInSize, out.data(), kDsmOutSize,
                           &returned, nullptr) ||
        returned < 20)
        return false;
    if (out_len)
        *out_len = returned;
    return true;
}

// Small RAII wrappers for the three resource kinds used by the hybrid backend.
// They make every early-return in init() clean up what was acquired so far.
class ModuleHandle {
public:
    ModuleHandle() = default;
    ~ModuleHandle() { reset(); }
    ModuleHandle(const ModuleHandle&) = delete;
    ModuleHandle& operator=(const ModuleHandle&) = delete;

    void reset(HMODULE module = nullptr) {
        if (module_)
            ::FreeLibrary(module_);
        module_ = module;
    }
    HMODULE get() const { return module_; }
    explicit operator bool() const { return module_ != nullptr; }

private:
    HMODULE module_ = nullptr;
};

class FileHandle {
public:
    FileHandle() = default;
    ~FileHandle() { reset(); }
    FileHandle(const FileHandle&) = delete;
    FileHandle& operator=(const FileHandle&) = delete;

    void reset(HANDLE handle = INVALID_HANDLE_VALUE) {
        if (valid())
            ::CloseHandle(handle_);
        handle_ = handle;
    }
    HANDLE get() const { return handle_; }
    bool valid() const { return handle_ != nullptr && handle_ != INVALID_HANDLE_VALUE; }

private:
    HANDLE handle_ = INVALID_HANDLE_VALUE;
};

class PawnDevice {
public:
    PawnDevice() = default;
    ~PawnDevice() { reset(); }
    PawnDevice(const PawnDevice&) = delete;
    PawnDevice& operator=(const PawnDevice&) = delete;

    void adopt(HANDLE handle, pfn_close closer) {
        reset();
        handle_ = handle;
        close_ = closer;
    }
    void reset() {
        if (handle_) {
            if (close_)
                close_(handle_);
            handle_ = nullptr;
        }
        close_ = nullptr;
    }
    HANDLE get() const { return handle_; }

private:
    HANDLE handle_ = nullptr;
    pfn_close close_ = nullptr;
};

class HybridEc final : public IEc {
public:
    ~HybridEc() override { release_resources(); }

    bool init(std::string* err) override {
        if (inited_)
            return true;
        write_unresponsive_.store(false, std::memory_order_release);

        lib_.reset(::LoadLibraryW(L"C:\\Program Files\\PawnIO\\PawnIOLib.dll"));
        if (!lib_) {
            if (err)
                *err = "PawnIOLib.dll 未安装（需要 PawnIO）";
            return false;
        }
        open_ = cfc::dll_symbol<pfn_open>(lib_.get(), "pawnio_open");
        load_ = cfc::dll_symbol<pfn_load>(lib_.get(), "pawnio_load");
        exec_ = cfc::dll_symbol<pfn_exec>(lib_.get(), "pawnio_execute");
        close_ = cfc::dll_symbol<pfn_close>(lib_.get(), "pawnio_close");
        if (!open_ || !load_ || !exec_ || !close_) {
            if (err)
                *err = "PawnIOLib 导出缺失";
            release_resources();
            return false;
        }

        HANDLE pawn = nullptr;
        const HRESULT hr = open_(&pawn);
        if (FAILED(hr)) {
            if (err)
                *err = "pawnio_open 失败，请用管理员运行";
            release_resources();
            return false;
        }
        pawn_.adopt(pawn, close_);

        const std::wstring dir = exe_dir_w();
        const std::wstring candidates[] = {
            L"C:\\Program Files\\PawnIO\\modules\\LpcACPIEC.bin",
            L"C:\\Program Files\\PawnIO\\LpcACPIEC.bin",
            dir + L"\\LpcACPIEC.bin",
        };
        std::vector<UCHAR> blob;
        for (const auto& p : candidates) {
            HANDLE f = ::CreateFileW(p.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr,
                                     OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
            if (f == INVALID_HANDLE_VALUE)
                continue;
            const DWORD sz = ::GetFileSize(f, nullptr);
            if (sz == INVALID_FILE_SIZE || sz == 0 || sz > 64u * 1024u * 1024u) {
                ::CloseHandle(f);
                continue;
            }
            blob.resize(sz);
            DWORD got = 0;
            const BOOL read_ok = ::ReadFile(f, blob.data(), sz, &got, nullptr);
            ::CloseHandle(f);
            if (!read_ok || got != sz) {
                blob.clear();
                continue;
            }
            break;
        }
        if (blob.empty()) {
            if (err)
                *err = "LpcACPIEC.bin 未找到";
            release_resources();
            return false;
        }
        if (FAILED(load_(pawn_.get(), blob.data(), blob.size()))) {
            if (err)
                *err = "LpcACPIEC.bin 加载失败";
            release_resources();
            return false;
        }

        bridge_.reset(open_bridge());
        if (!bridge_.valid())
            log("DCHU AcpiBridge 不可用，RPM 读取会失败");
        else
            log("hybrid EC: PawnIO duty + DCHU _DSM RPM");

        // 0x99 manual duty only takes effect in the EC's Custom fan mode.
        // Without this, a fresh boot stays in Auto and every 0x99 write is
        // ignored (high temperature, still 0 RPM). The firmware's current
        // FanMode (data item 121) is captured first so set_auto() can put it
        // back when the fans are handed over instead of leaving Custom behind.
        dchu_.reset(::LoadLibraryW(L"C:\\Program Files (x86)\\ControlCenter\\InsydeDCHU.dll"));
        if (dchu_) {
            dchu_set_ = cfc::dll_symbol<pfn_dchu_set>(dchu_.get(), "SetDCHU_Data");
            dchu_get_ = cfc::dll_symbol<pfn_dchu_get>(dchu_.get(), "GetDCHU_Data_Buffer");
            if (dchu_get_) {
                unsigned char original[64] = {};
                const int gr = dchu_get_(121, original);
                if (gr != 0) {
                    std::memcpy(dchu_saved_mode_, original, sizeof(dchu_saved_mode_));
                    dchu_mode_saved_ = true;
                    logf("DCHU fan mode before takeover: {},{},{},{} (ret={})",
                         dchu_saved_mode_[0], dchu_saved_mode_[1], dchu_saved_mode_[2],
                         dchu_saved_mode_[3], gr);
                } else {
                    log("DCHU GetDCHU_Data_Buffer(FanMode) returned 0; original fan mode unknown");
                }
            } else {
                log("InsydeDCHU.dll 缺少 GetDCHU_Data_Buffer，无法读取或恢复原风扇模式");
            }
            if (dchu_set_) {
                dchu_custom_active_ = enter_custom_mode_locked();
            } else {
                log("InsydeDCHU.dll 缺少 SetDCHU_Data，无法切 Custom 模式");
            }
        } else {
            log("InsydeDCHU.dll 不可用，无法切 Custom 模式");
        }

        // 0x99 duty writes are only honoured in the EC's Custom fan mode. If
        // that mode could not be confirmed, every later set_speed would be
        // silently ignored by the EC while returning success - refuse to init
        // instead of pretending the backend is healthy.
        if (!dchu_custom_active_) {
            if (err)
                *err = "无法确认 EC 已进入 DCHU Custom 风扇模式（0x99 手动占空比会被忽略）；"
                       "请确认 ControlCenter/InsydeDCHU 可用后重试";
            errorf("HybridEc init: DCHU Custom fan mode not confirmed; refusing to start");
            release_resources();
            return false;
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
        if (dchu_set_ && (!dchu_custom_active_ || dchu_restored_)) {
            // A previous set_auto() handed the fans back to the firmware's own
            // fan mode, where 0x99 duty writes are ignored: retake Custom first.
            // If the retake cannot be confirmed, fail the write so the control
            // loop reports it and retries instead of claiming success.
            if (!enter_custom_mode_locked()) {
                note_write_failure("dchu custom");
                return -1;
            }
            dchu_restored_ = false;
        }

        // Strictly follow the curve: no auto handoff, no minimum-duty clamp.
        // If the curve asks for a duty below the fan's start threshold, the fan
        // simply stops until the curve rises again.
        const auto duty = static_cast<std::uint8_t>(percent * 255 / 100);
        if (!write_duty(fan, duty)) {
            note_write_failure("set duty");
            return -1;
        }
        auto_[fan - 1] = false;
        note_write_success();
        return 0;
    }

    int set_auto(int fan) override {
        if (fan != 1 && fan != 2)
            return -1;
        std::lock_guard lock(mu_);
        if (!release_fan(fan)) {
            note_write_failure("release");
            return -1;
        }
        auto_[fan - 1] = true;
        note_write_success();
        // Both fans are released: put the firmware FanMode captured in init()
        // back. A failure here is reported so Engine retries / surfaces it.
        if (auto_[0] && auto_[1] && dchu_set_ && !dchu_restored_) {
            if (!restore_fan_mode_locked())
                return -1;
        }
        return 0;
    }

    bool read_rpms(int* fan1_rpm, int* fan2_rpm) override {
        if (!fan1_rpm || !fan2_rpm)
            return false;
        *fan1_rpm = -1;
        *fan2_rpm = -1;
        std::lock_guard lock(mu_);
        std::array<unsigned char, kDsmOutSize> out{};
        DWORD got = 0;
        if (!dsm_live(bridge_.get(), out, &got)) {
            debugf("hybrid EC: DCHU _DSM RPM read failed");
            return false;
        }
        // ACPI_EVAL_OUTPUT_BUFFER header is 16 bytes; PK0C payload starts at +16.
        const size_t base = 16;
        if (got < base + 6) {
            debugf("hybrid EC: DCHU _DSM RPM reply too short ({} bytes)", got);
            return false;
        }
        const auto raw_at = [&](size_t off) {
            return (static_cast<unsigned>(out[off]) << 8) | out[off + 1];
        };
        *fan1_rpm = static_cast<int>(raw_at(base + 2));
        *fan2_rpm = static_cast<int>(raw_at(base + 4));
        // RPM read failures are reported through read_rpms()'s return value.
        // They must not touch the duty-write health state: a broken optional
        // tachometer is not evidence that the fan write path failed.
        return true;
    }

    const char* backend() const override { return "PawnIO-DCHU"; }
    bool unresponsive() const override {
        return write_unresponsive_.load(std::memory_order_acquire);
    }

private:
    HRESULT pio_read(int port, ULONG64* val) {
        ULONG64 in[1] = {static_cast<ULONG64>(port)};
        ULONG64 out[1] = {0};
        SIZE_T ret = 0;
        const HRESULT hr = exec_(pawn_.get(), "ioctl_pio_read", in, 1, out, 1, &ret);
        // The reply is only valid when PawnIO reports one output element;
        // a success HRESULT with ret == 0 would otherwise yield a bogus 0.
        if (FAILED(hr) || ret < 1)
            return FAILED(hr) ? hr : E_FAIL;
        if (val)
            *val = out[0];
        return hr;
    }

    HRESULT pio_write(int port, int value) {
        ULONG64 in[2] = {static_cast<ULONG64>(port), static_cast<ULONG64>(value)};
        ULONG64 out[1] = {0};
        SIZE_T ret = 0;
        return exec_(pawn_.get(), "ioctl_pio_write", in, 2, out, 0, &ret);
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

    // Switches the EC to the DCHU "Custom" fan mode (FanMode 6) that accepts
    // 0x99 manual duty writes. When GetDCHU_Data_Buffer is available the write
    // is verified by reading the item back.
    bool enter_custom_mode_locked() {
        unsigned char custom[4] = {6, 0, 0, 1}; // FanMode 6 = Custom
        // Intentional: when readback is available the readback value decides
        // success, not SetDCHU_Data's return code. In DCHU, the method id can
        // be returned even when the write was skipped (e.g. already in Custom
        // mode before this call), and what matters physically is that FanMode
        // reads back as 6 with the expected layout.
        const int r = dchu_set_(121, custom, 4);
        bool confirmed = false;
        if (dchu_get_) {
            unsigned char check[64] = {};
            const int gr = dchu_get_(121, check);
            if (gr == 0 || std::memcmp(check, custom, sizeof(custom)) != 0) {
                errorf("DCHU fan mode -> custom not confirmed (set ret={}, get ret={}, "
                       "readback {},{},{},{}); manual duty may be ignored",
                       r, gr, check[0], check[1], check[2], check[3]);
                return false;
            }
            logf("DCHU fan mode -> custom (ret={})", r);
            confirmed = true;
        } else {
            if (r == 0)
                log("DCHU fan mode -> custom returned 0 (no readback available to confirm)");
            else
                logf("DCHU fan mode -> custom (ret={})", r);
            confirmed = r != 0;
        }
        if (!confirmed)
            return false;
        // Only a confirmed Custom switch clears the handed-back state so a
        // failed retake keeps retrying on the next duty write.
        dchu_restored_ = false;
        dchu_custom_active_ = true;
        auto_[0] = false;
        auto_[1] = false;
        return true;
    }

    // Restores the FanMode captured in init(). Without a captured value the
    // firmware mode is left untouched (never guessed) and only a log is kept.
    bool restore_fan_mode_locked() {
        if (!dchu_mode_saved_) {
            if (!dchu_restore_warned_) {
                dchu_restore_warned_ = true;
                log("DCHU 原风扇模式未捕获，交还时不改动固件风扇模式");
            }
            return true;
        }
        const int r = dchu_set_(121, dchu_saved_mode_, 4);
        unsigned char check[64] = {};
        const int gr = dchu_get_(121, check);
        if (gr == 0 || std::memcmp(check, dchu_saved_mode_, sizeof(dchu_saved_mode_)) != 0) {
            errorf("DCHU fan mode restore failed (set ret={}, get ret={}, want {},{},{},{}, "
                   "readback {},{},{},{}); fans may stay in Custom",
                   r, gr, dchu_saved_mode_[0], dchu_saved_mode_[1], dchu_saved_mode_[2],
                   dchu_saved_mode_[3], check[0], check[1], check[2], check[3]);
            return false;
        }
        dchu_restored_ = true;
        dchu_custom_active_ = false;
        logf("DCHU fan mode restored to {},{},{},{} (ret={})", dchu_saved_mode_[0],
             dchu_saved_mode_[1], dchu_saved_mode_[2], dchu_saved_mode_[3], r);
        return true;
    }

    void note_write_failure(const char* what) {
        ++consecutive_write_failures_;
        const auto now = std::chrono::steady_clock::now();
        if (first_write_failure_at_.time_since_epoch().count() == 0)
            first_write_failure_at_ = now;
        if (!degraded_) {
            degraded_ = true;
            errorf("EC write transaction failed ({}); retrying on the next cycle", what);
        } else if (consecutive_write_failures_ % 10 == 0) {
            logf("EC writes still failing ({}); {} consecutive failures", what,
                 consecutive_write_failures_);
        }
        // A transient miss is retried by Control; a port/controller that keeps
        // refusing writes must be reported as unresponsive so Control halts
        // software control and hands the fans back to EC auto instead of
        // retrying forever on a stale manual duty.
        const bool window_exceeded =
            now - first_write_failure_at_ >= std::chrono::seconds(10);
        if (!write_unresponsive_.load(std::memory_order_acquire) &&
            (consecutive_write_failures_ >= kMaxWriteFailures || window_exceeded)) {
            write_unresponsive_.store(true, std::memory_order_release);
            errorf("EC duty writes failed {} times over {} ms ({}); marking backend unresponsive",
                   consecutive_write_failures_,
                   static_cast<long long>(std::chrono::duration_cast<std::chrono::milliseconds>(
                                              now - first_write_failure_at_)
                                              .count()),
                   what);
        }
    }

    void note_write_success() {
        consecutive_write_failures_ = 0;
        first_write_failure_at_ = {};
        if (degraded_) {
            degraded_ = false;
            log("EC responding again");
        }
    }

    // Close child resources before unloading the libraries that implement them.
    void release_resources() {
        // Destroyed without a finished set_auto() hand-back (e.g. start() aborted
        // after init): put the firmware FanMode back on a best-effort basis.
        if (dchu_set_ && dchu_custom_active_ && dchu_mode_saved_ && !dchu_restored_) {
            const int r = dchu_set_(121, dchu_saved_mode_, 4);
            unsigned char check[64] = {};
            const bool ok = dchu_get_ && dchu_get_(121, check) != 0 &&
                            std::memcmp(check, dchu_saved_mode_, sizeof(dchu_saved_mode_)) == 0;
            if (ok)
                logf("DCHU fan mode restored on shutdown (ret={})", r);
            else
                errorf("DCHU fan mode restore on shutdown failed (set ret={}); fans may stay in Custom", r);
        }
        dchu_.reset();
        dchu_set_ = nullptr;
        dchu_get_ = nullptr;
        dchu_mode_saved_ = false;
        dchu_custom_active_ = false;
        dchu_restored_ = false;
        dchu_restore_warned_ = false;
        pawn_.reset();
        bridge_.reset();
        lib_.reset();
        open_ = nullptr;
        load_ = nullptr;
        exec_ = nullptr;
        close_ = nullptr;
        inited_ = false;
        degraded_ = false;
        consecutive_write_failures_ = 0;
        first_write_failure_at_ = {};
    }

    ModuleHandle lib_;
    ModuleHandle dchu_;
    PawnDevice pawn_;
    FileHandle bridge_;
    pfn_open open_ = nullptr;
    pfn_load load_ = nullptr;
    pfn_exec exec_ = nullptr;
    pfn_close close_ = nullptr;
    pfn_dchu_set dchu_set_ = nullptr;
    pfn_dchu_get dchu_get_ = nullptr;
    bool dchu_mode_saved_ = false;
    bool dchu_custom_active_ = false;
    bool dchu_restored_ = false;
    bool dchu_restore_warned_ = false;
    unsigned char dchu_saved_mode_[4] = {};
    bool auto_[2] = {false, false};
    std::mutex mu_;
    bool inited_ = false;
    bool degraded_ = false;
    static constexpr int kMaxWriteFailures = 5;
    int consecutive_write_failures_ = 0;
    std::chrono::steady_clock::time_point first_write_failure_at_{};
    std::atomic<bool> write_unresponsive_{false};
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

    bool read_rpms(int* fan1_rpm, int* fan2_rpm) override {
        if (!fan1_rpm || !fan2_rpm)
            return false;
        std::lock_guard lock(mu_);
        // A plausible tachometer: fans stall below ~10% duty.
        const auto rpm_of = [&](int index) {
            const int duty = auto_[index] ? 20 : speed_[index];
            return duty < 10 ? 0 : duty * 38;
        };
        *fan1_rpm = rpm_of(0);
        *fan2_rpm = rpm_of(1);
        return true;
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
        return make_timed_ec(std::make_unique<HybridEc>());
    if (backend == "wmi")
        return make_timed_ec(make_wmi_ec());

    // auto: prefer the driverless WMI path, fall back to PawnIO.
    auto wmi = make_timed_ec(make_wmi_ec());
    std::string why;
    if (wmi->init(&why))
        return wmi;
    logf("WMI backend unavailable ({}); falling back to PawnIO", why);
    return make_timed_ec(std::make_unique<HybridEc>());
}
std::unique_ptr<IEc> make_sim_ec() { return std::make_unique<SimEc>(); }

} // namespace cfc
