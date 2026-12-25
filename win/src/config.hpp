#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace cfc {

// Per-fan duty ceiling for ordinary curve targets and Fan Assist. The fan
// target itself comes exclusively from curve.toml; the legacy
// temperature/power tuning keys are ignored on load. Emergency paths
// (safety_temp forcing 100% and Force Cooling) are not capped by max_speed.
struct FanLimits {
    int max_speed = 100; // percent, ceiling for ordinary curve and Fan Assist targets
};

// dGPU idle detection, from the [gpu_detect] table.
struct GpuDetect {
    bool enabled = false;
    int64_t delay_ms = 30000;
    int sleep_temp = 60;
    std::vector<std::string> proc_exclude; // substring match, case sensitive
};

struct Config {
    FanLimits cpu;
    FanLimits gpu;
    FanLimits gpu_cpu_only;

    bool debug_log = false;

    // "auto" (package DTS when the CPU reports it, otherwise the hottest core),
    // "package", or "core". See [general] cpu_temp_source.
    std::string cpu_temp_source = "auto";

    // Which backend drives the fans: "auto" (WMI first, PawnIO fallback),
    // "wmi" (BIOS WMBB only, no driver) or "pawnio".
    std::string ec_backend = "auto";

    // Where the CPU temperature comes from: "auto" (MSR, EC fallback),
    // "pawnio" (MSR only) or "wmi" (EC only, no driver).
    std::string temp_source = "auto";

    // State of the main window's PCIe power saving switch; applied again on
    // startup so a plan selected before reboot keeps the setting.
    bool pcie_saving = false;

    GpuDetect gpu_detect;
};

// Validates every field and rejects the whole file on the first problem.
std::optional<Config> load_config(const std::string& path);

// Rewrites [general] keys in place (used by the tray menu to switch the backend
// and the temperature source). Unknown keys and comments elsewhere are kept.
bool update_config_keys(const std::string& path,
                        const std::vector<std::pair<std::string, std::string>>& values);

// Rewrites one boolean [general] key as raw true/false.
bool update_config_flag(const std::string& path, const std::string& key, bool value);

} // namespace cfc
