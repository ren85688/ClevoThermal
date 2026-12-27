#include "sensors.hpp"
#include "sensors_test_hooks.hpp"
#include "sensors_timeout.hpp"

#include "dts.hpp"
#include "cpu_topology.hpp"
#include "gpu_detect.hpp"
#include "gpu_text.hpp"
#include "log.hpp"
#include "platform.hpp"
#include "msr.hpp"
#include "wmi_acpi.hpp"
#include "win_dll.hpp"

#include <windows.h>
#include <shlobj.h>
#include <setupapi.h>
#include <cwchar>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cerrno>
#include <cmath>
#include <cpuid.h>
#include <cstdio>
#include <cstdlib>
#include <format>
#include <mutex>
#include <shared_mutex>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

namespace cfc {
namespace {

// Intel MSRs. Documented in the SDM; the Linux build reads the same quantities
// through coretemp and the RAPL powercap driver.
constexpr std::uint32_t kMsrRaplPowerUnit = 0x606;    // energy unit in bits 12:8
constexpr std::uint32_t kMsrPkgEnergyStatus = 0x611;  // 32-bit package counter
constexpr std::uint32_t kMsrPkgThermStatus = 0x1B1;   // package temperature
constexpr std::uint32_t kMsrThermStatus = 0x19C;      // per-core temperature
constexpr std::uint32_t kMsrTempTarget = 0x1A2;       // TjMax in bits 23:16

// Dynamic refresh policy for the cached "auto" hottest-core scan (see
// temp_c()). The package thermal status is a socket-level sensor and can lag
// behind a single hot core, so it cannot replace the per-core scan. The old
// 5000 ms cool TTL let a single-core spike stay invisible for up to three
// default 2 s samples; the limits below bound that delay:
//   * hot (>= 80 C package or cached core): rescan on every sample;
//   * warm (>= 75 C): shorten the cool TTL to at most 1 s;
//   * rising package temperature/load: rescan immediately (small step or
//     accumulated rise since the last core scan);
//   * stable cool: keep the base TTL (default 2 s) so repeated rapid calls
//     still reuse the cached scan;
//   * topology changes immediately invalidate the cache.
constexpr int kCoreHotRefreshC = 80;
constexpr int kCoreWarmRefreshC = 75;
constexpr long long kCoreWarmScanTtlMs = 1000;
constexpr int kCorePkgRiseStepC = 2;   // rise between adjacent samples
constexpr int kCorePkgRiseWindowC = 3; // accumulated rise since last core scan
constexpr long long kDefaultCoreScanTtlMs = 2000;

std::atomic<long long> g_core_scan_ttl_ms{kDefaultCoreScanTtlMs};
std::mutex g_test_topology_mu;
bool g_test_topology_active = false;
std::vector<std::uint32_t> g_test_topology;
std::atomic<bool> g_disable_gpu_detection_for_test{false};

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

// Enumerate present PCI devices rather than installed display drivers. A
// driverless display controller still advertises the PCI class 03 compatible
// ID. Any incomplete enumeration, non-Intel display device, or multiple
// display controllers must keep GPU presence Unknown unless a meter works.
PciGpuEvidence pci_gpu_evidence() {
    HDEVINFO devices = ::SetupDiGetClassDevsW(nullptr, L"PCI", nullptr,
                                             DIGCF_PRESENT | DIGCF_ALLCLASSES);
    if (devices == INVALID_HANDLE_VALUE)
        return PciGpuEvidence::Unknown;
    struct Cleanup {
        HDEVINFO h;
        ~Cleanup() { ::SetupDiDestroyDeviceInfoList(h); }
    } cleanup{devices};
    int displays = 0;
    bool intel_only = true;
    for (DWORD index = 0;; ++index) {
        SP_DEVINFO_DATA dev{};
        dev.cbSize = sizeof(dev);
        if (!::SetupDiEnumDeviceInfo(devices, index, &dev)) {
            if (::GetLastError() != ERROR_NO_MORE_ITEMS)
                return PciGpuEvidence::Unknown;
            break;
        }
        wchar_t ids[2048]{};
        DWORD type = 0, size = 0;
        if (!::SetupDiGetDeviceRegistryPropertyW(devices, &dev, SPDRP_COMPATIBLEIDS,
                &type, reinterpret_cast<PBYTE>(ids), sizeof(ids) - sizeof(wchar_t), &size) ||
            type != REG_MULTI_SZ || size > sizeof(ids) - sizeof(wchar_t))
            return PciGpuEvidence::Unknown;
        bool display = false;
        // Buffer is zero-initialized; a spare terminating wchar_t is retained.
        for (const wchar_t* p = ids; *p; p += std::wcslen(p) + 1) {
            if (std::wstring_view(p).starts_with(L"PCI\\CC_03")) {
                display = true;
                break;
            }
        }
        if (!display)
            continue;
        ++displays;
        wchar_t hardware[2048]{};
        if (!::SetupDiGetDeviceRegistryPropertyW(devices, &dev, SPDRP_HARDWAREID,
                &type, reinterpret_cast<PBYTE>(hardware), sizeof(hardware) - sizeof(wchar_t), &size) ||
            type != REG_MULTI_SZ || size > sizeof(hardware) - sizeof(wchar_t))
            return PciGpuEvidence::Unknown;
        if (!std::wstring_view(hardware).starts_with(L"PCI\\VEN_8086&"))
            intel_only = false;
    }
    if (displays == 1 && intel_only)
        return PciGpuEvidence::IntegratedOnly;
    if (displays > 0)
        return PciGpuEvidence::DiscreteCandidate;
    return PciGpuEvidence::Unknown;
}

enum class System32FileState { Missing, Present, Unknown };

// LoadLibraryEx(L"nvml.dll", ..., LOAD_LIBRARY_SEARCH_SYSTEM32) searches
// System32. Probe that exact target file so ERROR_MOD_NOT_FOUND from a missing
// dependency is not mistaken for "nvml.dll is not installed".
System32FileState nvml_file_in_system32() {
    wchar_t sys[MAX_PATH]{};
    const UINT n = ::GetSystemDirectoryW(sys, MAX_PATH);
    if (n == 0 || n >= MAX_PATH)
        return System32FileState::Unknown;
    std::wstring path(sys, n);
    if (path.empty() || path.back() != L'\\')
        path.push_back(L'\\');
    path += L"nvml.dll";
    const DWORD attr = ::GetFileAttributesW(path.c_str());
    if (attr != INVALID_FILE_ATTRIBUTES) {
        return (attr & FILE_ATTRIBUTE_DIRECTORY) != 0 ? System32FileState::Unknown
                                                      : System32FileState::Present;
    }
    const DWORD err = ::GetLastError();
    if (err == ERROR_FILE_NOT_FOUND || err == ERROR_PATH_NOT_FOUND)
        return System32FileState::Missing;
    return System32FileState::Unknown;
}

// Runs a command with a hard timeout and captures its stdout+stderr. The
// shared platform helper drains the pipe while the child runs, terminates on
// timeout and reaps the child inside the timeout budget.
QueryStatus run_capture(const std::wstring& cmdline, int timeout_ms, std::string& out) {
    switch (run_process_capture(cmdline, std::chrono::milliseconds(timeout_ms), &out)) {
    case ProcessStatus::Ok:
        return QueryStatus::Ok;
    case ProcessStatus::Timeout:
        return QueryStatus::Timeout;
    case ProcessStatus::ReapFailed:
    case ProcessStatus::Failed:
    default:
        return QueryStatus::Failed;
    }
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
        if (!msr_.init(err))
            return false;
        // Processor topology is normally fixed for this sensor instance. Cache
        // each active processor group's logical CPU count once (capped at 64
        // per group, the affinity mask width) so every core-temperature scan
        // does not query the OS topology again. refresh_topology_snapshot()
        // still re-checks it on each sample so an OS topology change (CPU
        // hot-add/offline or a changed test topology) invalidates the cache.
        std::vector<DWORD> initial_counts = query_cpu_group_counts(
            [] { return ::GetActiveProcessorGroupCount(); },
            [](WORD g) { return ::GetActiveProcessorCount(g); });
        bool synthetic = false;
        if (sensors_test::test_topology_active()) {
            const auto fake = sensors_test::test_topology();
            if (!fake.empty()) {
                initial_counts.assign(fake.begin(), fake.end());
                synthetic = true;
            }
        }
        {
            std::lock_guard topo_lock(topology_mu_);
            group_cpu_counts_ = std::move(initial_counts);
            synthetic_topology_ = synthetic;
        }
        std::uint64_t unit = 0;
        if (!msr_.read(kMsrRaplPowerUnit, &unit)) {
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
        if (!msr_.read(kMsrPkgEnergyStatus, &energy)) {
            if (err)
                *err = "cannot read MSR 0x611 (CPU package energy counter)";
            return false;
        }

        // CPUID.06H:EAX[0] = digital thermal sensor, [6] = package thermal status.
        int eax = 0, ebx = 0, ecx = 0, edx = 0;
        __cpuid(6, eax, ebx, ecx, edx);
        has_dts_ = (eax & 0x1) != 0;
        has_pts_ = (eax & 0x40) != 0;
        if (sensors_test::test_topology_active()) {
            // Synthetic test topology: the fake MSR hooks supply both package
            // and core thermal status, so do not let the host CPUID (for
            // example a CI VM that masks DTS/PTS) skip the core scan paths.
            has_dts_ = true;
            has_pts_ = true;
        }

        std::uint64_t target = 0;
        if (msr_.read(kMsrTempTarget, &target))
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

        // auto: max(package, hottest core). The package readout is one MSR and
        // is sampled on every call. The hottest-core scan reads one MSR per
        // logical CPU (24+ reads plus affinity switches), so its result is
        // cached only while the CPU is cool and stable:
        //   * hot (>= 80 C)        -> scan every call
        //   * warm (>= 75 C)       -> TTL at most 1 s
        //   * package rising       -> scan immediately (load change)
        //   * topology changed     -> invalidate and scan
        //   * stable cool          -> base TTL (default 2 s)
        // An expired, failed refresh falls back to package only - a stale core
        // value is never reported as current.
        const auto pkg = read_package();
        int core = 0;
        if (has_dts_) {
            const auto now = std::chrono::steady_clock::now();
            std::lock_guard cache_lock(core_cache_mu_);
            std::vector<DWORD> topo_counts;
            const bool topology_changed = refresh_topology_snapshot(topo_counts);
            if (topology_changed) {
                logf("CPU topology changed ({} active processor group(s)); invalidating core "
                     "temperature scan cache",
                     topo_counts.size());
                core_cache_valid_ = false;
                core_cache_c_ = -1;
                pkg_at_core_scan_ = -1;
            }
            const auto base_ttl = sensors_test::core_scan_ttl();
            const auto warm_ttl =
                std::min(base_ttl, std::chrono::milliseconds(kCoreWarmScanTtlMs));
            const bool warm = (pkg && *pkg >= kCoreWarmRefreshC) ||
                              (core_cache_valid_ && core_cache_c_ >= kCoreWarmRefreshC);
            const bool hot = (pkg && *pkg >= kCoreHotRefreshC) ||
                             (core_cache_valid_ && core_cache_c_ >= kCoreHotRefreshC);
            const bool pkg_rising =
                pkg &&
                ((last_pkg_valid_ && *pkg - last_pkg_c_ >= kCorePkgRiseStepC) ||
                 (core_cache_valid_ && pkg_at_core_scan_ >= 0 &&
                  *pkg - pkg_at_core_scan_ >= kCorePkgRiseWindowC));
            const bool expired =
                !core_cache_valid_ || now - core_cache_at_ >= (warm ? warm_ttl : base_ttl);
            if (topology_changed || hot || expired || pkg_rising) {
                const int fresh = read_max_core();
                const auto done = std::chrono::steady_clock::now();
                core_cache_at_ = done;
                if (fresh > 0) {
                    core_cache_c_ = fresh;
                    core_cache_valid_ = true;
                    pkg_at_core_scan_ = pkg ? *pkg : -1;
                } else {
                    core_cache_c_ = -1;
                    core_cache_valid_ = false;
                    pkg_at_core_scan_ = -1;
                }
            }
            if (pkg) {
                last_pkg_c_ = *pkg;
                last_pkg_valid_ = true;
            } else {
                last_pkg_valid_ = false;
            }
            if (core_cache_valid_)
                core = core_cache_c_;
        }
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
        // Diagnostics run on the auxiliary executor/channel so a slow or hung
        // debug read cannot hold the critical temperature channel.
        const bool pkg_ok = msr_.read_aux(kMsrPkgThermStatus, &pkg);
        const bool core_ok = msr_.read_aux(kMsrThermStatus, &core);
        const int pkg_margin = pkg_ok ? static_cast<int>((pkg >> 16) & 0x7F) : -1;
        const bool pkg_valid = pkg_ok && ((pkg >> 31) & 1) != 0;
        const int core_margin = core_ok ? static_cast<int>((core >> 16) & 0x7F) : -1;
        return std::format(
            "0x1B1 {} valid={} margin={} ({} C); 0x19C {} margin={} ({} C); maxcore={} C; "
            "TjMax={}; PTS={} DTS={}",
            pkg_ok ? "ok" : "fail", pkg_valid, pkg_margin,
            pkg_margin >= 0 ? margin_to_c(pkg_margin) : -1, core_ok ? "ok" : "fail", core_margin,
            core_margin >= 0 ? margin_to_c(core_margin) : -1, read_max_core(true), tjmax_,
            has_pts_, has_dts_);
    }

    std::optional<std::uint64_t> energy_uj() {
        // Guards the RAPL wrap state. temp_c()/debug() never touch these fields
        // and must not wait on this lock, so a slow energy read cannot block the
        // core temperature channel.
        std::lock_guard lock(energy_mu_);
        if (use_ec_)
            return std::nullopt; // no MSR, so no RAPL counter
        std::uint64_t v = 0;
        if (!msr_.read_aux(kMsrPkgEnergyStatus, &v))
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
        if (!msr_.read(kMsrPkgThermStatus, &v))
            return std::nullopt;
        if (((v >> 31) & 1) == 0)
            return std::nullopt; // readout not valid yet
        return margin_to_c(static_cast<int>((v >> 16) & 0x7F));
    }

    // Refresh the cached per-group logical CPU counts and report whether the
    // topology changed. Called with core_cache_mu_ held (before a core scan);
    // read_max_core() takes topology_mu_ only briefly to copy the snapshot, so
    // lock order is core_cache_mu_ -> topology_mu_ with no reverse edge.
    bool refresh_topology_snapshot(std::vector<DWORD>& counts_out) const {
        std::vector<DWORD> current;
        bool synthetic = false;
        if (sensors_test::test_topology_active()) {
            const auto fake = sensors_test::test_topology();
            if (!fake.empty()) {
                current.assign(fake.begin(), fake.end());
                synthetic = true;
            }
        }
        if (!synthetic) {
            current = query_cpu_group_counts(
                [] { return ::GetActiveProcessorGroupCount(); },
                [](WORD g) { return ::GetActiveProcessorCount(g); });
        }
        std::lock_guard topo_lock(topology_mu_);
        const bool changed =
            current != group_cpu_counts_ || synthetic != synthetic_topology_;
        if (changed) {
            group_cpu_counts_ = std::move(current);
            synthetic_topology_ = synthetic;
        }
        counts_out = group_cpu_counts_;
        return changed;
    }

    // Reads IA32_THERM_STATUS on every logical CPU and returns the hottest one.
    // Reading it only on the calling thread's core was the reason a lightly
    // loaded machine could report a cold, idle core as "the CPU temperature".
    // Uses group affinities so >64-logical-processor systems scan every group,
    // and only restores the saved affinity if reading it actually succeeded.
    int read_max_core(bool aux = false) const {
        HANDLE thread = ::GetCurrentThread();
        GROUP_AFFINITY saved{};
        std::vector<DWORD> counts;
        bool synthetic = false;
        {
            std::lock_guard topo_lock(topology_mu_);
            counts = group_cpu_counts_;
            synthetic = synthetic_topology_;
        }
        const bool affinity_saved =
            !synthetic && ::GetThreadGroupAffinity(thread, &saved) != 0;

        int best = -1;
        if (counts.empty()) {
            counts = query_cpu_group_counts(
                [] { return ::GetActiveProcessorGroupCount(); },
                [](WORD g) { return ::GetActiveProcessorCount(g); });
        }
        for (std::size_t g = 0; g < counts.size(); ++g) {
            const DWORD count = counts[g];
            for (DWORD i = 0; i < count; ++i) {
                if (!synthetic) {
                    GROUP_AFFINITY ga{};
                    ga.Group = static_cast<WORD>(g);
                    ga.Mask = static_cast<KAFFINITY>(1) << i;
                    if (!::SetThreadGroupAffinity(thread, &ga, nullptr))
                        continue;
                }
                std::uint64_t v = 0;
                const bool ok =
                    aux ? msr_.read_aux(kMsrThermStatus, &v) : msr_.read(kMsrThermStatus, &v);
                if (ok && ((v >> 31) & 1) != 0) {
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
    // Critical (temperature) + auxiliary (energy/debug) MSR channels, owned by
    // this sensor instance so Reload gets fresh handles.
    mutable msr::Session msr_;
    // Cache for the "auto" source hottest-core scan (see temp_c()).
    mutable std::mutex core_cache_mu_;
    mutable bool core_cache_valid_ = false;
    mutable int core_cache_c_ = -1;
    mutable std::chrono::steady_clock::time_point core_cache_at_{};
    // Dynamic-refresh trend state (all guarded by core_cache_mu_).
    mutable bool last_pkg_valid_ = false;
    mutable int last_pkg_c_ = -1;
    mutable int pkg_at_core_scan_ = -1;
    // Active logical processors per processor group, captured in open_msr()
    // and refreshed by refresh_topology_snapshot() when the OS topology changes.
    mutable std::mutex topology_mu_;
    mutable std::vector<DWORD> group_cpu_counts_;
    mutable bool synthetic_topology_ = false;
    mutable std::mutex energy_mu_;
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
        // Unique lock: never unload nvml.dll while a concurrent query still
        // runs. The TimedSensors tasks also hold a shared_ptr to this object, so
        // in normal operation the destructor only runs after every in-flight
        // NVML/nvidia-smi call has returned.
        std::unique_lock lock(lifecycle_mu_);
        close_nvml_locked();
    }

    GpuPresence detect() {
        std::unique_lock lock(lifecycle_mu_);
        smi_ = find_nvidia_smi();
        const NvmlProbe nvml = try_nvml();
        if (nvml == NvmlProbe::Present)
            return GpuPresence::Present;

        bool smi_found = !smi_.empty();
        bool smi_query_ok = false;
        bool smi_has_name = false;
        if (smi_found) {
            std::string out;
            const std::wstring cmd = L"\"" + smi_ + L"\" --query-gpu=name --format=csv,noheader";
            const QueryStatus status = run_capture(cmd, kNvidiaSmiTimeoutMs, out);
            smi_query_ok = status == QueryStatus::Ok;
            if (smi_query_ok) {
                name_ = trim(out);
                smi_has_name = !name_.empty();
            }
            if (smi_query_ok && smi_has_name)
                logf("NVIDIA GPU detected through nvidia-smi: {}", name_);
            else
                logf("nvidia-smi GPU probe was inconclusive (status={}, empty={})",
                     status == QueryStatus::Ok ? "ok"
                                               : status == QueryStatus::Timeout ? "timeout" : "failed",
                     smi_query_ok && !smi_has_name);
        }

        const GpuPresence presence =
            classify_gpu_detection(nvml, smi_found, smi_query_ok, smi_has_name,
                                   pci_gpu_evidence());
        if (presence == GpuPresence::Absent)
            log("no NVIDIA GPU confirmed; fan 2 uses the CPU-only curve");
        else if (presence == GpuPresence::Unknown)
            log("NVIDIA GPU detection inconclusive (driver/NVML unavailable or probe failed); "
                "GPU state is unknown");
        return presence;
    }

    QueryStatus meter(GpuMeter* out) {
        // Shared lifecycle lock allows gpu_meter and gpu_clients (separate
        // executors, disjoint mutable state) to run concurrently while still
        // serializing against detect/destruction. meter_mu_ guards NVML state,
        // the nvidia-smi meter cache and the NVML backoff schedule.
        std::shared_lock life(lifecycle_mu_);
        std::lock_guard lock(meter_mu_);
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
    // Caller holds lifecycle_mu_ exclusively (try_nvml/detect/destructor).
    void close_nvml_locked() {
        if (nvml_) {
            // nvmlShutdown is only valid after a successful nvmlInit_v2.
            if (nvml_initialized_ && nvml_shutdown_)
                nvml_shutdown_();
            ::FreeLibrary(nvml_);
        }
        nvml_ = nullptr;
        nvml_initialized_ = false;
        dev_ = nullptr;
        nvml_init_ = nullptr;
        nvml_shutdown_ = nullptr;
        nvml_handle_ = nullptr;
        nvml_temp_ = nullptr;
        nvml_power_ = nullptr;
        nvml_util_ = nullptr;
        nvml_name_ = nullptr;
        nvml_ok_ = false;
        nvml_backoff_ms_ = 0;
        nvml_retry_at_ = {};
    }

    void clear_nvml_symbols_locked() {
        nvml_init_ = nullptr;
        nvml_shutdown_ = nullptr;
        nvml_handle_ = nullptr;
        nvml_temp_ = nullptr;
        nvml_power_ = nullptr;
        nvml_util_ = nullptr;
        nvml_name_ = nullptr;
    }

    NvmlProbe try_nvml() {
        // Load only from System32. A bare-name LoadLibraryW would search the
        // application directory first, letting a fake nvml.dll next to cfc.exe
        // run with administrator rights on portable installs.
        HMODULE mod = ::LoadLibraryExW(L"nvml.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
        if (!mod) {
            const DWORD load_error = ::GetLastError();
            const System32FileState file = nvml_file_in_system32();
            const NvmlProbe probe = classify_nvml_load_failure(
                file == System32FileState::Present, file != System32FileState::Unknown);
            if (probe == NvmlProbe::NoLibrary) {
                logf("nvml.dll is absent from System32 (load error {}); NVML is not installed",
                     load_error);
                return probe;
            }
            logf("nvml.dll load failed (winerr {}; System32 file {}); GPU state will be treated as "
                 "unknown",
                 load_error,
                 file == System32FileState::Present ? "exists" : "presence unknown");
            return probe;
        }

        nvml_init_ = nvml_symbol<FnInit>(mod, "nvmlInit_v2");
        nvml_shutdown_ = nvml_symbol<FnShutdown>(mod, "nvmlShutdown");
        nvml_handle_ = nvml_symbol<FnHandle>(mod, "nvmlDeviceGetHandleByIndex_v2");
        nvml_temp_ = nvml_symbol<FnTemp>(mod, "nvmlDeviceGetTemperature");
        nvml_power_ = nvml_symbol<FnPower>(mod, "nvmlDeviceGetPowerUsage");
        nvml_util_ = nvml_symbol<FnUtil>(mod, "nvmlDeviceGetUtilizationRates");
        nvml_name_ = nvml_symbol<FnName>(mod, "nvmlDeviceGetName");

        const bool exports_ok = nvml_required_exports_present(
            nvml_init_ != nullptr, nvml_shutdown_ != nullptr, nvml_handle_ != nullptr,
            nvml_temp_ != nullptr, nvml_power_ != nullptr, nvml_util_ != nullptr);
        if (!exports_ok) {
            log("nvml.dll is missing required exports (nvmlShutdown included); GPU state will be "
                "treated as unknown");
            clear_nvml_symbols_locked();
            ::FreeLibrary(mod);
            return NvmlProbe::Failed;
        }
        const int init_rc = nvml_init_();
        if (!nvml_init_succeeded(init_rc)) {
            // Initialization failed: nvmlShutdown must not be called and no
            // stale function pointers may survive the DLL unload.
            logf("nvmlInit_v2 failed (rc {}); GPU state will be treated as unknown", init_rc);
            clear_nvml_symbols_locked();
            ::FreeLibrary(mod);
            return NvmlProbe::Failed;
        }
        nvml_initialized_ = true;
        nvml_ = mod;

        const int handle_rc = nvml_handle_(0, &dev_);
        if (handle_rc != nvml_rc::kSuccess || dev_ == nullptr) {
            const NvmlProbe probe = classify_nvml_handle_result(handle_rc, dev_ != nullptr);
            if (probe == NvmlProbe::NoDevice)
                log("NVML initialized but reported no device at index 0");
            else
                logf("NVML device handle query failed (rc {}); GPU state will be treated as unknown",
                     handle_rc);
            close_nvml_locked();
            return probe;
        }

        if (nvml_name_) {
            char name[96]{};
            if (nvml_name_(dev_, name, sizeof(name)) == nvml_rc::kSuccess)
                name_ = name;
        }
        nvml_ok_ = true;
        logf("NVIDIA GPU detected through NVML: {}", name_);
        return NvmlProbe::Present;
    }

    QueryStatus nvml_meter(GpuMeter* out) {
        unsigned temp = 0;
        // Do not clear nvml_ok_ here: meter() owns the retry/backoff state so a
        // transient failure does not disable NVML for the whole process.
        if (nvml_temp_(dev_, 0, &temp) != nvml_rc::kSuccess)
            return QueryStatus::Failed;
        double power = 0.0;
        unsigned milliwatts = 0;
        if (nvml_power_(dev_, &milliwatts) == nvml_rc::kSuccess)
            power = milliwatts / 1000.0;
        int util = 0;
        bool util_valid = false;
        NvmlUtilization usage{};
        if (nvml_util_(dev_, &usage) == nvml_rc::kSuccess) {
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
        std::shared_lock life(lifecycle_mu_);
        std::lock_guard lock(clients_mu_);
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
    bool nvml_initialized_ = false;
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
    // Lock order: lifecycle_mu_ (shared) -> meter_mu_ / clients_mu_. detect()
    // and the destructor take lifecycle_mu_ exclusively and never take the inner
    // locks, so there is no cycle.
    mutable std::shared_mutex lifecycle_mu_;
    mutable std::mutex meter_mu_;
    mutable std::mutex clients_mu_;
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
        if (sensors_test::gpu_detection_disabled()) {
            gpu_presence_.store(GpuPresence::Absent, std::memory_order_release);
            return;
        }
        const GpuPresence presence = gpu_.detect();
        gpu_presence_.store(presence, std::memory_order_release);
    }

    std::optional<int> cpu_temp_c() override { return cpu_.temp_c(); }
    std::optional<std::uint64_t> cpu_energy_uj() override { return cpu_.energy_uj(); }
    GpuPresence gpu_presence() const override {
        return gpu_presence_.load(std::memory_order_acquire);
    }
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
    std::atomic<GpuPresence> gpu_presence_{GpuPresence::Unknown};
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

    GpuPresence gpu_presence() const override { return GpuPresence::Present; }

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

namespace sensors_test {

void set_core_scan_ttl(std::chrono::milliseconds ttl) {
    g_core_scan_ttl_ms.store(ttl.count() > 0 ? ttl.count() : kDefaultCoreScanTtlMs,
                             std::memory_order_release);
}

std::chrono::milliseconds core_scan_ttl() {
    return std::chrono::milliseconds(g_core_scan_ttl_ms.load(std::memory_order_acquire));
}

void set_test_topology(std::vector<std::uint32_t> logical_per_group) {
    std::lock_guard lock(g_test_topology_mu);
    g_test_topology = std::move(logical_per_group);
    g_test_topology_active = !g_test_topology.empty();
}

void clear_test_topology() {
    std::lock_guard lock(g_test_topology_mu);
    g_test_topology.clear();
    g_test_topology_active = false;
}

bool test_topology_active() {
    std::lock_guard lock(g_test_topology_mu);
    return g_test_topology_active;
}

std::vector<std::uint32_t> test_topology() {
    std::lock_guard lock(g_test_topology_mu);
    return g_test_topology;
}

void set_disable_gpu_detection_for_test(bool disable) {
    g_disable_gpu_detection_for_test.store(disable, std::memory_order_release);
}

bool gpu_detection_disabled() {
    return g_disable_gpu_detection_for_test.load(std::memory_order_acquire);
}

} // namespace sensors_test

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
