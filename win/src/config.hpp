#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace cfc {

// One fan's tuning table. Immutable once loaded, so threads may share a pointer.
struct FanParams {
    int target_temp = 0;      // C
    int temp_offset = 0;      // C, half-width of the dead band
    int step = 0;             // percent per adjustment
    int max_speed = 100;      // percent, hard ceiling
    int interval_ms = 0;      // control period, converted from seconds
    int power_sample_count = 0;
    std::vector<std::pair<int, int>> min_speed_list; // (power W, speed %), ascending
};

// dGPU idle detection, from the [gpu_detect] table.
struct GpuDetect {
    bool enabled = false;
    int64_t delay_ms = 30000;
    int sleep_temp = 60;
    std::vector<std::string> proc_exclude; // substring match, case sensitive
};

struct Config {
    FanParams cpu;
    FanParams gpu;
    FanParams gpu_cpu_only;

    bool debug_log = false;
    int hw_detect_interval_ms = 1000;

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
