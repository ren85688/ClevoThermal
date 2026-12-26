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

// Non-blocking auxiliary polling interface implemented by the timed sensor
// wrapper used in production. Each channel runs on its existing per-domain
// TimedExecutor worker; the sampler calls start once and polls from its normal
// loop, so a blocked energy/GPU/process query never adds a waiting thread or
// blocks CPU temperature sampling. At most one request per channel is in
// flight (no queueing / result pile-up). After a timeout the channel returns
// Unavailable while the detached native call is still running; once it returns,
// start automatically clears the executor latch and resumes polling.
enum class AuxStartStatus { Started, Busy, Unavailable };
enum class AuxPollStatus {
    Idle,     // no request in flight
    Pending,  // request still running
    Ok,       // completed; output holds the task result (energy may be nullopt)
    Failed,   // task threw or completed without a usable result
    Timeout,  // deadline expired or channel unavailable
};

class IAuxSensorPoller {
public:
    virtual ~IAuxSensorPoller() = default;

    virtual AuxStartStatus start_energy() = 0;
    virtual AuxPollStatus poll_energy(std::optional<std::uint64_t>* out) = 0;

    virtual AuxStartStatus start_gpu_meter() = 0;
    virtual AuxPollStatus poll_gpu_meter(GpuMeter* out) = 0;

    virtual AuxStartStatus start_gpu_clients(const std::vector<std::string>& exclude) = 0;
    virtual AuxPollStatus poll_gpu_clients(GpuProcList* out) = 0;
};

std::unique_ptr<ISensors> make_real_sensors(const std::string& cpu_temp_source = "auto",
                                            const std::string& temp_source = "auto");
std::unique_ptr<ISensors> make_sim_sensors();

} // namespace cfc
