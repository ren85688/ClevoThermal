#include "sensors.hpp"
#include "sensors_timeout.hpp"

#include "dts.hpp"
#include "gpu_text.hpp"
#include "log.hpp"
#include "platform.hpp"
#include "msr.hpp"
#include "wmi_acpi.hpp"
#include "win_dll.hpp"

#include <windows.h>
#include <shlobj.h>

#include <algorithm>
#include <chrono>
#include <cerrno>
#include <cmath>
#include <cpuid.h>
#include <cstdio>
#include <cstdlib>
#include <format>
#include <string>
#include <string_view>
#include <thread>
#include <utility>

namespace cfc {
namespace {

// Intel MSRs. Documented in the SDM; the Linux build reads the same quantities
// through coretemp and the RAPL powercap driver.
constexpr std::uint32_t kMsrRaplPowerUnit = 0x606;    // energy unit in bits 12:8
constexpr std::uint32_t kMsrPkgEnergyStatus = 0x611;  // 32-bit package counter
constexpr std::uint32_t kMsrPkgThermStatus = 0x1B1;   // package temperature
constexpr std::uint32_t kMsrThermStatus = 0x19C;      // per-core temperature
constexpr std::uint32_t kMsrTempTarget = 0x1A2;       // TjMax in bits 23:16

// NVML retry backoff after a transient meter failure (first retry after 2 s,
// doubling up to 30 s). Kept below the 3-strike sensor-fault window so a single
// failed sample during a driver hiccup can recover before the sampler trips.
constexpr int kNvmlInitialBackoffMs = 2000;
constexpr int kNvmlMaxBackoffMs = 30000;

std::string trim(std::string_view sv) {
    while (!sv.empty() && (sv.front() == ' ' || sv.front() == '\t' || sv.front() == '\r'))
        sv.remove_prefix(1);
    while (!sv.empty() && (sv.back() == ' ' || sv.back() == '\t' || sv.back() == '\r'))
        sv.remove_suffix(1);
    return std::string(sv);
}

std::wstring find_nvidia_smi() {
    wchar_t sys[MAX_PATH]{};
    if (::GetSystemDirectoryW(sys, MAX_PATH)) {
        std::wstring p = std::wstring(sys) + L"\\nvidia-smi.exe";
        if (::GetFileAttributesW(p.c_str()) != INVALID_FILE_ATTRIBUTES)
            return p;
    }
    PWSTR pf = nullptr;
    if (SUCCEEDED(::SHGetKnownFolderPath(FOLDERID_ProgramFiles, 0, nullptr, &pf)) && pf) {
        std::wstring p = std::wstring(pf) + L"\\NVIDIA Corporation\\NVSMI\\nvidia-smi.exe";
        ::CoTaskMemFree(pf);
        if (::GetFileAttributesW(p.c_str()) != INVALID_FILE_ATTRIBUTES)
            return p;
    }
    return {};
}

// Runs a command with a hard timeout and captures its stdout+stderr. A stuck
// driver process is terminated rather than left to block the sampler forever.
QueryStatus run_capture(const std::wstring& cmdline, int timeout_ms, std::string& out) {
    // The budget starts before CreatePipe/CreateProcessW: everything this helper
    // does - creation, draining, termination grace - is charged to timeout_ms so
    // the worst-case cost is strictly below the outer sensor executor deadline.
    const auto deadline =
        std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
    SECURITY_ATTRIBUTES sa{};
    sa.nLength = sizeof(sa);
    sa.bInheritHandle = TRUE;

    HANDLE rd = nullptr, wr = nullptr;
    if (!::CreatePipe(&rd, &wr, &sa, 64 * 1024))
        return QueryStatus::Failed;
    ::SetHandleInformation(rd, HANDLE_FLAG_INHERIT, 0);

    // A child with STARTF_USESTDHANDLES needs a real stdin handle; NUL keeps
    // nvidia-smi from inheriting the GUI's (nonexistent) console handles.
    HANDLE nul = ::CreateFileW(L"NUL", GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, &sa,
                               OPEN_EXISTING, 0, nullptr);

    STARTUPINFOW si{};
    si.cb = sizeof(si);
    si.dwFlags = STARTF_USESTDHANDLES | STARTF_USESHOWWINDOW;
    si.wShowWindow = SW_HIDE;
    si.hStdOutput = wr;
    si.hStdError = wr; // merged: diagnostics are only appended to the log
    si.hStdInput = nul;

    PROCESS_INFORMATION pi{};
    std::wstring cmd = cmdline; // CreateProcessW may modify the buffer
    const BOOL ok = ::CreateProcessW(nullptr, cmd.data(), nullptr, nullptr, TRUE, CREATE_NO_WINDOW,
                                     nullptr, nullptr, &si, &pi);
    ::CloseHandle(wr);
    if (nul != INVALID_HANDLE_VALUE)
        ::CloseHandle(nul);
    if (!ok) {
        ::CloseHandle(rd);
        return QueryStatus::Failed;
    }

    out.clear();
    char buf[4096];
    constexpr std::size_t kMaxCaptureBytes = 1024 * 1024;
    bool capture_ok = true;
    const auto drain_available = [&] {
        for (;;) {
            DWORD available = 0;
            if (!::PeekNamedPipe(rd, nullptr, 0, nullptr, &available, nullptr) || available == 0)
                return true;
            const DWORD want = available < sizeof(buf) ? available : sizeof(buf);
            DWORD got = 0;
            if (!::ReadFile(rd, buf, want, &got, nullptr) || got == 0)
                return true;
            if (out.size() + got > kMaxCaptureBytes)
                return false;
            out.append(buf, got);
        }
    };

    // Drain stdout/stderr while the child runs. Waiting for exit first can
    // deadlock when the child fills the pipe and blocks on its next write.
    bool timed_out = false;
    bool process_exited = false;
    for (;;) {
        capture_ok = drain_available();
        if (!capture_ok) {
            ::TerminateProcess(pi.hProcess, 1);
            break;
        }
        if (::WaitForSingleObject(pi.hProcess, 0) != WAIT_TIMEOUT) {
            process_exited = true;
            break;
        }
        const auto now = std::chrono::steady_clock::now();
        if (now >= deadline) {
            timed_out = true;
            ::TerminateProcess(pi.hProcess, 1);
            break;
        }
        const auto remaining =
            std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now).count();
        ::WaitForSingleObject(pi.hProcess,
                              static_cast<DWORD>(std::clamp<long long>(remaining, 1, 10)));
    }
    if (process_exited && capture_ok)
        capture_ok = drain_available();
    ::CloseHandle(rd);

    if (!process_exited) {
        // TerminateProcess is asynchronous: give the child a short exit grace
        // carved out of the SAME deadline (at most 200 ms), never an extra
        // open-ended wait that would push the call past timeout_ms.
        const auto now = std::chrono::steady_clock::now();
        const auto remaining_ms =
            std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now).count();
        const DWORD grace = static_cast<DWORD>(std::clamp<long long>(remaining_ms, 0, 200));
        if (grace > 0)
            ::WaitForSingleObject(pi.hProcess, grace);
    }
    DWORD code = 0;
    ::GetExitCodeProcess(pi.hProcess, &code);
    ::CloseHandle(pi.hThread);
    ::CloseHandle(pi.hProcess);

    if (timed_out)
        return QueryStatus::Timeout;
    if (!capture_ok)
        return QueryStatus::Failed;
    // Empty output is a valid answer for --query-compute-apps (no clients), so
    // only a non-zero exit code marks the call as failed.
    if (code != 0)
        return QueryStatus::Failed;
    return QueryStatus::Ok;
}

struct NvmlUtilization {
    unsigned gpu = 0;
    unsigned memory = 0;
};

template <class Fn>
Fn nvml_symbol(HMODULE mod, const char* name) {
    return cfc::dll_symbol<Fn>(mod, name);
}

class CpuSensors {
public:
    // source: "auto" | "package" | "core" (which MSR readout).
    // temp_source: "auto" | "pawnio" | "wmi" (which backend supplies the CPU
    // temperature; "pawnio" = MSR, "wmi" = EC through the BIOS WMI interface).
    bool open(std::string* err, const std::string& source, const std::string& temp_source) {
        if (temp_source == "wmi" || temp_source == "ec")
            return open_ec(err);
        if (temp_source == "pawnio" || temp_source == "msr")
            return open_msr(err, source);

        if (open_msr(err, source))
            return true;
        // auto: MSR needs PawnIO; when that is not available, EC through WMI is
        // a driverless fallback that still tracks the CPU temperature well
        // enough for the fan curve.
        std::string why;
        if (open_ec(&why)) {
            log("CPU MSR unavailable; temperature now from EC via WMI");
            return true;
        }
        if (err)
            *err = why;
        return false;
    }

    bool open_msr(std::string* err, const std::string& source) {
        if (!msr::init(err))
            return false;
        // Processor count is fixed for this sensor instance. GetSystemInfo used
        // to run on every core scan (up to 24 times per temperature refresh).
        SYSTEM_INFO si{};
        ::GetSystemInfo(&si);
        logical_processors_ = std::max<DWORD>(1, std::min<DWORD>(si.dwNumberOfProcessors, 64));
        std::uint64_t unit = 0;
        if (!msr::read(kMsrRaplPowerUnit, &unit)) {
            if (err)
                *err = "cannot read MSR 0x606 (Intel CPU + PawnIO required)";
            return false;
        }
        // bits 12:8 hold the energy status unit: 1 / 2^esu joules per tick.
        esu_ = static_cast<unsigned>((unit >> 8) & 0x1F);
        if (esu_ == 0 || esu_ > 20) {
            if (err)
                *err = "RAPL energy unit invalid (MSR 0x606 unusable)";
            return false;
        }
        uj_per_tick_ = 1.0e6 / static_cast<double>(1u << esu_);

        std::uint64_t energy = 0;
        if (!msr::read(kMsrPkgEnergyStatus, &energy)) {
            if (err)
                *err = "cannot read MSR 0x611 (CPU package energy counter)";
            return false;
        }

        // CPUID.06H:EAX[0] = digital thermal sensor, [6] = package thermal status.
        int eax = 0, ebx = 0, ecx = 0, edx = 0;
        __cpuid(6, eax, ebx, ecx, edx);
        has_dts_ = (eax & 0x1) != 0;
        has_pts_ = (eax & 0x40) != 0;

        std::uint64_t target = 0;
        if (msr::read(kMsrTempTarget, &target))
            tjmax_ = static_cast<int>((target >> 16) & 0xFF);
        if (tjmax_ <= 0 || tjmax_ > 127) {
            tjmax_ = 100;
            log("TjMax (MSR 0x1A2) unavailable; assuming 100 C");
        }

        // A package readout that is zero or flagged invalid means the MSR exists
        // but does not describe this CPU; in that case the hottest core is used.
        Source want = Source::Auto;
        if (source == "package")
            want = Source::Package;
        else if (source == "core")
            want = Source::Core;

        if (want == Source::Package) {
            if (!read_package().has_value()) {
                if (err)
                    *err = "MSR 0x1B1 has no valid package temperature reading";
                return false;
            }
        } else if (want == Source::Core) {
            if (!has_dts_ || read_max_core() <= 0) {
                if (err)
                    *err = "core temperature MSR 0x19C unavailable";
                return false;
            }
        } else {
            // auto: prefer the package sensor, but also sample every core; the
            // final value is the larger of the two so a cold or stale package
            // readout cannot under-report a hot core.
            const bool pkg_ok = read_package().has_value();
            const bool core_ok = has_dts_ && read_max_core() > 0;
            if (!pkg_ok && !core_ok) {
                if (err)
                    *err = "no usable CPU temperature MSR (0x1B1 / 0x19C)";
                return false;
            }
            if (!pkg_ok)
                log("package thermal status unavailable; using the hottest core");
        }
        source_ = want;

        logf("CPU sensors: RAPL 1/2^{} J, temp source={}, TjMax={}, PTS={}, DTS={}", esu_,
             temp_source_name(), tjmax_, has_pts_, has_dts_);
        return true;
    }

    const char* backend_name() const { return use_ec_ ? "EC" : "MSR"; }

    bool open_ec(std::string* err) {
        std::string why;
        if (!wmi::open(&why)) {
            if (err)
                *err = "EC 温度不可用：" + why;
            return false;
        }
        wmi::FanInfo info;
        if (!wmi::read_fan_info(1, &info) || (info.local_c < 0 && info.remote_c < 0)) {
            if (err)
                *err = "EC 温度读取失败（WMBB 方法不匹配或 ECOK=0）";
            return false;
        }
        use_ec_ = true;
        log("CPU temperature source: EC via WMI (fan 1 local/remote)");
        return true;
    }

    std::optional<int> temp_c() {
        if (use_ec_)
            return ec_temp();
        if (source_ == Source::Package)
            return read_package();

        if (source_ == Source::Core) {
            const int t = read_max_core();
            return t > 0 ? std::optional<int>(t) : std::nullopt;
        }

        // auto: max(package, hottest core)
        const auto pkg = read_package();
        const int core = has_dts_ ? read_max_core() : 0;
        if (pkg && core > 0)
            return std::max(*pkg, core);
        if (pkg)
            return pkg;
        if (core > 0)
            return core;
        return std::nullopt;
    }

    std::string debug() const {
        if (use_ec_) {
            wmi::FanInfo info;
            if (!wmi::read_fan_info(1, &info))
                return "EC (WMI) fan1: 读取失败";
            return std::format("EC (WMI) fan1 duty={} local={} C remote={} C", info.duty,
                               info.local_c, info.remote_c);
        }
        std::uint64_t pkg = 0;
        std::uint64_t core = 0;
        const bool pkg_ok = msr::read(kMsrPkgThermStatus, &pkg);
        const bool core_ok = msr::read(kMsrThermStatus, &core);
        const int pkg_margin = pkg_ok ? static_cast<int>((pkg >> 16) & 0x7F) : -1;
        const bool pkg_valid = pkg_ok && ((pkg >> 31) & 1) != 0;
        const int core_margin = core_ok ? static_cast<int>((core >> 16) & 0x7F) : -1;
        return std::format(
            "0x1B1 {} valid={} margin={} ({} C); 0x19C {} margin={} ({} C); maxcore={} C; "
            "TjMax={}; PTS={} DTS={}",
            pkg_ok ? "ok" : "fail", pkg_valid, pkg_margin,
            pkg_margin >= 0 ? margin_to_c(pkg_margin) : -1, core_ok ? "ok" : "fail", core_margin,
            core_margin >= 0 ? margin_to_c(core_margin) : -1, read_max_core(), tjmax_, has_pts_,
            has_dts_);
    }

    std::optional<std::uint64_t> energy_uj() {
        if (use_ec_)
            return std::nullopt; // no MSR, so no RAPL counter
        std::uint64_t v = 0;
        if (!msr::read(kMsrPkgEnergyStatus, &v))
            return std::nullopt;
        const std::uint32_t raw = static_cast<std::uint32_t>(v & 0xFFFFFFFFu);
        if (have_last_ && raw < last_raw_) {
            // A counter that goes backwards is only a 32-bit wrap when the old
            // value was near the top and the new one near the bottom. S3 resume
            // or a CPU reset clears the counter to a small value: treat that as
            // a rebase, not a 2^32 wrap that would fabricate a huge power spike.
            const bool plausible_wrap = last_raw_ > 0x80000000u && raw < 0x80000000u;
            if (plausible_wrap)
                wraps_++;
            else
                wraps_ = 0;
        }
        last_raw_ = raw;
        have_last_ = true;

        // The hardware counter is 32 bits and wraps; fold the wrap count in so
        // Control can difference two readings.
        const std::uint64_t total = wraps_ * (1ULL << 32) + raw;
        return static_cast<std::uint64_t>(static_cast<double>(total) * uj_per_tick_);
    }

private:
    enum class Source { Auto, Package, Core };

    // EC fan 1 carries the CPU temperatures in its two 8-bit fields; the unused
    // one reads as 1 C on this EC, so both are filtered and the hotter wins.
    std::optional<int> ec_temp() const {
        wmi::FanInfo info;
        if (!wmi::read_fan_info(1, &info))
            return std::nullopt;
        int best = -1;
        if (info.local_c > best)
            best = info.local_c;
        if (info.remote_c > best)
            best = info.remote_c;
        if (best < 0)
            return std::nullopt;
        return best;
    }

    const char* temp_source_name() const {
        switch (source_) {
        case Source::Package:
            return "package (MSR 0x1B1)";
        case Source::Core:
            return "max core (MSR 0x19C)";
        default:
            return "auto: max(package 0x1B1, cores 0x19C)";
        }
    }

    // DTS digital readout is the margin below TjMax, not an absolute
    // temperature; see dts.hpp.
    int margin_to_c(int margin) const { return dts_margin_to_c(margin, tjmax_); }

    std::optional<int> read_package() const {
        std::uint64_t v = 0;
        if (!msr::read(kMsrPkgThermStatus, &v))
            return std::nullopt;
        if (((v >> 31) & 1) == 0)
            return std::nullopt; // readout not valid yet
        return margin_to_c(static_cast<int>((v >> 16) & 0x7F));
    }

    // Reads IA32_THERM_STATUS on every logical CPU and returns the hottest one.
    // Reading it only on the calling thread's core was the reason a lightly
    // loaded machine could report a cold, idle core as "the CPU temperature".
    // Uses group affinities so >64-logical-processor systems scan every group,
    // and only restores the saved affinity if reading it actually succeeded.
    int read_max_core() const {
        HANDLE thread = ::GetCurrentThread();
        GROUP_AFFINITY saved{};
        const bool affinity_saved = ::GetThreadGroupAffinity(thread, &saved) != 0;

        int best = -1;
        const WORD group_count = ::GetActiveProcessorGroupCount();
        for (WORD g = 0; g < group_count; ++g) {
            const DWORD count = ::GetActiveProcessorCount(g);
            for (DWORD i = 0; i < count && i < 64; ++i) {
                GROUP_AFFINITY ga{};
                ga.Group = g;
                ga.Mask = static_cast<KAFFINITY>(1) << i;
                if (!::SetThreadGroupAffinity(thread, &ga, nullptr))
                    continue;
                std::uint64_t v = 0;
                if (msr::read(kMsrThermStatus, &v) && ((v >> 31) & 1) != 0) {
                    const int temp = margin_to_c(static_cast<int>((v >> 16) & 0x7F));
                    if (temp > best)
                        best = temp;
                }
            }
        }
        if (affinity_saved)
            ::SetThreadGroupAffinity(thread, &saved, nullptr);
        return best;
    }

    bool use_ec_ = false;
    // GetSystemInfo covers the current processor group, hence the 64 cap. The
    // original scan used the same group; caching does not change which cores are
    // sampled, only removes repeated topology queries.
    DWORD logical_processors_ = 1;
    unsigned esu_ = 0;
    double uj_per_tick_ = 0.0;
    Source source_ = Source::Auto;
    bool has_dts_ = false;
    bool has_pts_ = false;
    int tjmax_ = 0;
    bool have_last_ = false;
    std::uint32_t last_raw_ = 0;
    std::uint64_t wraps_ = 0;
};

class GpuSensors {
public:
    ~GpuSensors() {
        if (nvml_) {
            if (nvml_shutdown_)
                nvml_shutdown_();
            ::FreeLibrary(nvml_);
        }
    }

    bool detect() {
        smi_ = find_nvidia_smi();
        if (try_nvml())
            return true;
        if (smi_.empty())
            return false;
        std::string out;
        const std::wstring cmd = L"\"" + smi_ + L"\" --query-gpu=name --format=csv,noheader";
        if (run_capture(cmd, kNvidiaSmiTimeoutMs, out) != QueryStatus::Ok)
            return false;
        name_ = trim(out);
        smi_ok_ = true;
        logf("NVIDIA GPU detected through nvidia-smi: {}", name_);
        return true;
    }

    QueryStatus meter(GpuMeter* out) {
        if (nvml_) {
            const auto now = std::chrono::steady_clock::now();
            if (nvml_ok_) {
                if (nvml_meter(out) == QueryStatus::Ok) {
                    if (nvml_backoff_ms_ != 0) {
                        nvml_backoff_ms_ = 0;
                        log("NVML meter recovered");
                    }
                    return QueryStatus::Ok;
                }
                // A single failed query (driver reset, GPU asleep, driver
                // upgrading) used to disable NVML for the rest of the process
                // and leave nvidia-smi (a process spawn per sample) as the only
                // source. Fall back to nvidia-smi now, but retry NVML later
                // with exponential backoff.
                nvml_ok_ = false;
                nvml_backoff_ms_ = std::min(nvml_backoff_ms_ > 0 ? nvml_backoff_ms_ * 2
                                                                  : kNvmlInitialBackoffMs,
                                            kNvmlMaxBackoffMs);
                nvml_retry_at_ = now + std::chrono::milliseconds(nvml_backoff_ms_);
                logf("NVML meter query failed; using nvidia-smi, retrying NVML in {} ms",
                     nvml_backoff_ms_);
            } else if (now >= nvml_retry_at_) {
                if (nvml_meter(out) == QueryStatus::Ok) {
                    nvml_ok_ = true;
                    nvml_backoff_ms_ = 0;
                    log("NVML meter recovered");
                    return QueryStatus::Ok;
                }
                nvml_backoff_ms_ = std::min(nvml_backoff_ms_ > 0 ? nvml_backoff_ms_ * 2
                                                                  : kNvmlInitialBackoffMs,
                                            kNvmlMaxBackoffMs);
                nvml_retry_at_ = now + std::chrono::milliseconds(nvml_backoff_ms_);
            }
        }
        return smi_meter(out);
    }

    // Short TTL cache around the nvidia-smi fallback: a control tick, a UI
// refresh and an idle check can all ask for the GPU within one sample period,
// and each uncached call would spawn a fresh nvidia-smi.exe process. 1.5 s is
// well below the fan-control sample period and collapses duplicate queries.
    QueryStatus smi_meter(GpuMeter* out) {
        const auto now = std::chrono::steady_clock::now();
        if (smi_cache_valid_ && now - smi_cache_at_ < kSmiCacheTtl) {
            if (smi_cache_status_ == QueryStatus::Ok && out)
                *out = smi_cache_meter_;
            return smi_cache_status_;
        }
        GpuMeter meter;
        const QueryStatus st = smi_meter_now(&meter);
        smi_cache_at_ = now;
        smi_cache_status_ = st;
        smi_cache_valid_ = true;
        if (st == QueryStatus::Ok)
            smi_cache_meter_ = meter;
        if (out && st == QueryStatus::Ok)
            *out = meter;
        return st;
    }

    QueryStatus smi_meter_now(GpuMeter* out) {
        if (smi_.empty())
            return QueryStatus::Failed;
        std::string text;
        const std::wstring cmd = L"\"" + smi_ +
                                 L"\" --query-gpu=temperature.gpu,power.draw,utilization.gpu "
                                 L"--format=csv,noheader,nounits";
        const auto st = run_capture(cmd, kNvidiaSmiTimeoutMs, text);
        if (st != QueryStatus::Ok)
            return st;
        // One line per GPU; the fan curve follows GPU 0, same as nvidia-smi's own
        // default on a single-dGPU laptop.
        GpuMeter meter;
        if (!parse_smi_meter_text(text, &meter))
            return QueryStatus::Failed; // no valid temperature line is not a reading
        if (out)
            *out = meter;
        return QueryStatus::Ok;
    }

    // NVML (nvml.dll, installed with the NVIDIA driver) returns the same
    // temperature/power/utilisation through an IOCTL. Spawning nvidia-smi every
    // sample costs a process creation each time and dominated this program's
    // background CPU use, so NVML is preferred and nvidia-smi stays only as a
    // fallback and for the process list.
    bool try_nvml() {
        // Load only from System32. A bare-name LoadLibraryW would search the
        // application directory first, letting a fake nvml.dll next to cfc.exe
        // run with administrator rights on portable installs.
        HMODULE mod = ::LoadLibraryExW(L"nvml.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
        if (!mod)
            return false;

        nvml_init_ = nvml_symbol<FnInit>(mod, "nvmlInit_v2");
        nvml_shutdown_ = nvml_symbol<FnShutdown>(mod, "nvmlShutdown");
        nvml_handle_ = nvml_symbol<FnHandle>(mod, "nvmlDeviceGetHandleByIndex_v2");
        nvml_temp_ = nvml_symbol<FnTemp>(mod, "nvmlDeviceGetTemperature");
        nvml_power_ = nvml_symbol<FnPower>(mod, "nvmlDeviceGetPowerUsage");
        nvml_util_ = nvml_symbol<FnUtil>(mod, "nvmlDeviceGetUtilizationRates");
        nvml_name_ = nvml_symbol<FnName>(mod, "nvmlDeviceGetName");

        if (!nvml_init_ || !nvml_handle_ || !nvml_temp_ || !nvml_power_ || !nvml_util_ ||
            nvml_init_() != 0) {
            if (nvml_shutdown_)
                nvml_shutdown_();
            ::FreeLibrary(mod);
            return false;
        }
        nvml_ = mod;

        if (nvml_handle_(0, &dev_) != 0 || dev_ == nullptr) {
            if (nvml_shutdown_)
                nvml_shutdown_();
            ::FreeLibrary(mod);
            nvml_ = nullptr;
            return false;
        }

        if (nvml_name_) {
            char name[96]{};
            if (nvml_name_(dev_, name, sizeof(name)) == 0)
                name_ = name;
        }
        nvml_ok_ = true;
        logf("NVIDIA GPU detected through NVML: {}", name_);
        return true;
    }

    QueryStatus nvml_meter(GpuMeter* out) {
        unsigned temp = 0;
        // Do not clear nvml_ok_ here: meter() owns the retry/backoff state so a
        // transient failure does not disable NVML for the whole process.
        if (nvml_temp_(dev_, 0, &temp) != 0)
            return QueryStatus::Failed;
        double power = 0.0;
        unsigned milliwatts = 0;
        if (nvml_power_(dev_, &milliwatts) == 0)
            power = milliwatts / 1000.0;
        int util = 0;
        bool util_valid = false;
        NvmlUtilization usage{};
        if (nvml_util_(dev_, &usage) == 0) {
            util = static_cast<int>(usage.gpu);
            util_valid = true;
        }

        out->temp_c = static_cast<int>(temp);
        out->power_w = power;
        out->util_pct = util < 0 ? 0 : (util > 100 ? 100 : util);
        out->util_valid = util_valid;
        return QueryStatus::Ok;
    }

    QueryStatus clients(const std::vector<std::string>& exclude, GpuProcList* out) {
        const auto now = std::chrono::steady_clock::now();
        if (clients_cache_valid_ && now - clients_cache_at_ < kClientsCacheTtl) {
            if (clients_cache_status_ != QueryStatus::Ok)
                return clients_cache_status_;
            out->names = clients_cache_names_;
            out->unidentified = clients_cache_unidentified_;
            out->in_use = gpu_clients_in_use(out->names, exclude);
            return QueryStatus::Ok;
        }
        if (smi_.empty())
            return QueryStatus::Failed;
        std::string text;
        const std::wstring cmd = L"\"" + smi_ +
                                 L"\" --query-compute-apps=pid,process_name "
                                 L"--format=csv,noheader";
        const auto st = run_capture(cmd, kNvidiaSmiTimeoutMs, text);
        clients_cache_at_ = now;
        clients_cache_status_ = st;
        clients_cache_valid_ = true;
        clients_cache_names_.clear();
        clients_cache_unidentified_ = false;
        if (st != QueryStatus::Ok)
            return st;

        GpuProcList parsed;
        parse_smi_compute_apps(text, &parsed);
        clients_cache_names_ = parsed.names;
        clients_cache_unidentified_ = parsed.unidentified;
        out->names = std::move(parsed.names);
        out->unidentified = parsed.unidentified;
        out->in_use = gpu_clients_in_use(out->names, exclude);
        return QueryStatus::Ok;
    }

private:
    using FnInit = int (*)();
    using FnShutdown = int (*)();
    using FnHandle = int (*)(unsigned, void**);
    using FnTemp = int (*)(void*, int, unsigned*);
    using FnPower = int (*)(void*, unsigned*);
    using FnUtil = int (*)(void*, NvmlUtilization*);
    using FnName = int (*)(void*, char*, unsigned);

    HMODULE nvml_ = nullptr;
    FnInit nvml_init_ = nullptr;
    FnShutdown nvml_shutdown_ = nullptr;
    FnHandle nvml_handle_ = nullptr;
    FnTemp nvml_temp_ = nullptr;
    FnPower nvml_power_ = nullptr;
    FnUtil nvml_util_ = nullptr;
    FnName nvml_name_ = nullptr;
    void* dev_ = nullptr;
    bool nvml_ok_ = false;
    // Retry schedule after a transient NVML failure; nvidia-smi covers samples
    // while NVML is backed off.
    int nvml_backoff_ms_ = 0;
    std::chrono::steady_clock::time_point nvml_retry_at_{};
    static constexpr auto kSmiCacheTtl = std::chrono::milliseconds(1500);
    static constexpr auto kClientsCacheTtl = std::chrono::milliseconds(2000);
    bool smi_ok_ = false;
    bool smi_cache_valid_ = false;
    std::chrono::steady_clock::time_point smi_cache_at_{};
    QueryStatus smi_cache_status_ = QueryStatus::Failed;
    GpuMeter smi_cache_meter_{};
    bool clients_cache_valid_ = false;
    std::chrono::steady_clock::time_point clients_cache_at_{};
    QueryStatus clients_cache_status_ = QueryStatus::Failed;
    std::vector<std::string> clients_cache_names_;
    bool clients_cache_unidentified_ = false;

    std::wstring smi_;
    std::string name_;
};

class RealSensors final : public ISensors {
public:
    RealSensors(std::string temp_source, std::string backend)
        : temp_source_(std::move(temp_source)), temp_backend_(std::move(backend)) {}

    bool open(std::string* err) override {
        // CPU sensors only. GPU detection is a separate optional step
        // (detect_gpu) run under its own budget by the timed wrapper.
        return cpu_.open(err, temp_source_, temp_backend_);
    }

    void detect_gpu() override {
        have_gpu_ = gpu_.detect();
        if (!have_gpu_)
            log("no NVIDIA GPU found; fan 2 uses the CPU-only table");
    }

    std::optional<int> cpu_temp_c() override { return cpu_.temp_c(); }
    std::optional<std::uint64_t> cpu_energy_uj() override { return cpu_.energy_uj(); }
    bool gpu_present() const override { return have_gpu_; }
    QueryStatus gpu_meter(GpuMeter* out) override { return gpu_.meter(out); }
    QueryStatus gpu_clients(const std::vector<std::string>& exclude, GpuProcList* out) override {
        return gpu_.clients(exclude, out);
    }
    std::string cpu_temp_debug() const override { return cpu_.debug(); }
    std::string temp_source_name() const override { return cpu_.backend_name(); }

private:
    std::string temp_source_;
    std::string temp_backend_;
    CpuSensors cpu_;
    GpuSensors gpu_;
    bool have_gpu_ = false;
};

// ---- simulation -----------------------------------------------------------

class SimSensors final : public ISensors {
public:
    std::string temp_source_name() const override { return "sim"; }

    bool open(std::string*) override {
        last_ = std::chrono::steady_clock::now();
        return true;
    }

    std::optional<int> cpu_temp_c() override {
        const double t = seconds();
        // 48-75 C wander, slow enough to look like a real workload.
        return static_cast<int>(60 + 12 * std::sin(t / 9.0) + 3 * std::sin(t / 2.3));
    }

    std::optional<std::uint64_t> cpu_energy_uj() override {
        const auto now = std::chrono::steady_clock::now();
        const double dt = std::chrono::duration<double>(now - last_).count();
        last_ = now;
        const double t = seconds();
        const double watts = 35 + 25 * (0.5 + 0.5 * std::sin(t / 9.0));
        energy_ += static_cast<std::uint64_t>(watts * dt * 1e6);
        return energy_;
    }

    bool gpu_present() const override { return true; }

    QueryStatus gpu_meter(GpuMeter* out) override {
        const double t = seconds();
        out->temp_c = static_cast<int>(52 + 10 * std::sin(t / 11.0));
        out->power_w = 25 + 15 * (0.5 + 0.5 * std::sin(t / 7.0));
        out->util_pct = static_cast<int>(30 + 30 * std::sin(t / 5.0));
        out->util_valid = true;
        return QueryStatus::Ok;
    }

    QueryStatus gpu_clients(const std::vector<std::string>& exclude, GpuProcList* out) override {
        (void)exclude;
        out->names = {"sim.exe"};
        out->unidentified = false;
        out->in_use = true;
        return QueryStatus::Ok;
    }

private:
    double seconds() const {
        return std::chrono::duration<double>(std::chrono::steady_clock::now() - start_).count();
    }

    std::chrono::steady_clock::time_point start_ = std::chrono::steady_clock::now();
    std::chrono::steady_clock::time_point last_ = start_;
    std::uint64_t energy_ = 0;
};

} // namespace

std::unique_ptr<ISensors> make_real_sensors(const std::string& cpu_temp_source,
                                           const std::string& temp_source) {
    // process_lifetime_latch=false: a single core timeout must not poison the
    // process for good. The user's Reload button always gets a fresh attempt;
    // the fresh backend is still bounded by the timed wrapper.
    return make_timed_sensors(std::make_unique<RealSensors>(cpu_temp_source, temp_source),
                              kDefaultSensorTimeout, false);
}
std::unique_ptr<ISensors> make_sim_sensors() { return std::make_unique<SimSensors>(); }

} // namespace cfc
