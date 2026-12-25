// Sensor backends: CPU temperature/energy via MSR, GPU via nvidia-smi.
#pragma once

#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace cfc {

// Timeout for one nvidia-smi invocation, including the exit grace after
// TerminateProcess. Strictly inside kDefaultSensorTimeout (6000 ms) with room
// to spare, so a slow child reports QueryStatus::Timeout from the backend
// itself instead of tripping the outer executor deadline.
constexpr int kNvidiaSmiTimeoutMs = 4000;

// How a query ended. A timeout means the reading is merely late, not broken.
enum class QueryStatus { Ok, Timeout, Failed };

// Result of GPU presence detection. Unknown means detection did not complete
// conclusively (timeout, driver/NVML initialization failure, broken fallback);
// it must NOT be treated like Absent (no NVIDIA GPU).
enum class GpuPresence { Absent, Present, Unknown };

struct GpuMeter {
    int temp_c = 0;
    double power_w = 0.0;
    int util_pct = 0;
    bool util_valid = false;
};

struct GpuProcList {
    std::vector<std::string> names;
    bool unidentified = false; // holders exist but the driver cannot name them
    bool in_use = false;       // some client survives the exclusion list
};

class ISensors {
public:
    virtual ~ISensors() = default;

    // Opens the CPU sensors; false is fatal for the caller.
    virtual bool open(std::string* err) = 0;

    virtual std::optional<int> cpu_temp_c() = 0;

    // Monotonic CPU package energy in micro-joules, wraps folded in.
    virtual std::optional<std::uint64_t> cpu_energy_uj() = 0;

    // Optional GPU detection (may load NVML / spawn nvidia-smi). Kept separate
    // from open() so a slow or hung GPU driver cannot fail the CPU sensor open;
    // after this call gpu_presence() reports Absent, Present or Unknown.
    virtual void detect_gpu() {}

    virtual GpuPresence gpu_presence() const = 0;
    virtual QueryStatus gpu_meter(GpuMeter* out) = 0;

    // gpu_clients reports which processes hold the GPU. This is the driver's own
    // accounting, not the set of open display handles.
    virtual QueryStatus gpu_clients(const std::vector<std::string>& exclude, GpuProcList* out) = 0;

    // Raw sensor state for /probe, e.g. the MSR values behind the CPU temperature.
    virtual std::string cpu_temp_debug() const { return {}; }

    // Which backend actually supplies the CPU temperature ("MSR" / "EC"), for
    // the status line. Empty when unknown.
    virtual std::string temp_source_name() const { return {}; }

    // True after a sensor backend call exceeded its deadline. Calls after that
    // fail fast instead of waiting on another hung driver invocation.
    virtual bool unresponsive() const { return false; }
};

std::unique_ptr<ISensors> make_real_sensors(const std::string& cpu_temp_source = "auto",
                                            const std::string& temp_source = "auto");
std::unique_ptr<ISensors> make_sim_sensors();

} // namespace cfc
