#pragma once

#include "config.hpp"
#include "control_law.hpp"
#include "curve.hpp"
#include "ec.hpp"
#include "sensors.hpp"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <mutex>
#include <optional>
#include <stop_token>
#include <string>
#include <thread>
#include <vector>

namespace cfc {

// What one fan thread needs for one control step, plus what the UI displays.
struct FanInput {
    int temp = 0;           // C
    double avg_power = 0.0; // W, optional display-only average of the newest 5 samples
    const FanLimits* params = nullptr;
    int speed = 0; // percent, last duty written
    int rpm = 0;   // measured
    int base_target = 0; // unassisted/unforced target; feeds Fan Assist, not its output
    bool write_error = false; // last EC write failed and no later write has succeeded

    // Curve mode (curve.toml): the temperature -> speed table that applies to
    // this fan, and the duty it selects right now. curve is null when the curve
    // is disabled, in which case the config.toml control law runs instead.
    const FanCurve* curve = nullptr;
    int curve_target = -1;

    // True while a GPU is Present or Unknown but no usable GPU temperature is
    // available yet (no reading has succeeded). The fan thread must then force
    // 100% (bypassing curve, max_speed, Fan Assist and slew) because its GPU
    // temperature source is unverified. Only an explicit Absent GPU or the
    // intentional idle pause may use the CPU-only curve. UI displays "--"
    // instead of a temperature for this fan.
    bool conservative_full = false;
};

struct Snapshot {
    FanInput fans[2];        // index 0 = fan 1 (CPU), 1 = fan 2 (GPU)
    bool gpu_mode = false;   // fan 2 is following the dGPU
    GpuPresence gpu_presence = GpuPresence::Unknown;
    bool cpu_temp_fault = false; // sustained CPU sensor failure: software control halted
    bool gpu_temp_fault = false; // sustained GPU meter failure: software control halted
    bool ec_unresponsive = false; // the EC backend latched a fault; software control halted
    EcFault ec_fault_reason = EcFault::None; // why ec_unresponsive was latched
    bool sensor_unresponsive = false; // MSR/PawnIO/NVML sensor call exceeded its deadline
    bool auto_restore_failed = false; // final EC auto request failed after a sensor fault
    PolicyOutput policy;     // evaluated once per sampler snapshot
};

class Control {
public:
    Control(const Config& cfg, IEc& ec, ISensors& sensors, const Curves* curves);

    // Opens the CPU sensors. Called before any worker starts; false is fatal.
    bool probe(std::string* err);

    // Carry cached display values and last applied duties across a full reload
    // or hot update. Call only while stopped and before start(). Temperatures in
    // the seeded Snapshot are display-only for the new instance: GPU readings
    // must succeed again, and CPU control keeps the fresh reading from probe().
    void seed_snapshot(const Snapshot& previous);
    // Keep readings/history/duties and preserve Force Cooling when it is still
    // enabled. Only rule families whose configuration changed are reset.
    void prepare_for_curves_update(const FanAssistConfig& previous_assist,
                                   bool rearm_force_cooling = false);
    // sample_now publishes one sample without waiting a full interval; used
    // after a hot settings update so new rules take effect promptly.
    void start(bool sample_now = false);
    void stop();

    Snapshot snapshot() const;
    std::uint64_t snapshot_sequence() const;
    // True once a sensor/EC fault or timeout has halted software control. Such
    // a Control cannot be restarted by a hot settings update: the latches are
    // permanent for this instance and Engine must reload instead.
    bool halted() const { return halt_requested(); }

private:
    void prime_startup_gpu();
    void sampler_loop(std::stop_token stop, bool sample_now);
    void fan_loop(std::stop_token stop, int fan);
    void halt_for_sensor_fault(bool cpu, const char* sensor, int failures);
    void latch_ec_unresponsive();
    void latch_sensor_unresponsive();
    bool any_sensor_fault() const {
        return cpu_fault_.load(std::memory_order_acquire) ||
               gpu_fault_.load(std::memory_order_acquire);
    }
    bool halt_requested() const {
        return any_sensor_fault() || ec_fault_.load(std::memory_order_acquire) ||
               sensor_fault_.load(std::memory_order_acquire);
    }

    const Config& cfg_;
    IEc& ec_;
    ISensors& sensors_;
    const Curves* curves_;

    mutable std::mutex mu_;
    Snapshot snap_;
    // Incremented after every published sampler snapshot. Fan threads wait on
    // this sequence with mu_; condition_variable_any lets the same wait also
    // observe std::stop_token, so stop() never waits for a sampling period.
    std::uint64_t snapshot_seq_ = 0;
    std::uint64_t start_snapshot_seq_ = 0; // require a new sample on every restart
    std::condition_variable_any data_cv_;
    bool seeded_ = false;
    std::atomic<int> fan_exits_{0};

    // The sampler's timer has its own lock; it never holds mu_ while sleeping.
    std::mutex sampler_mu_;
    std::condition_variable_any sampler_cv_;

    PowerHistory cpu_hist_;
    PowerHistory gpu_hist_;

    int last_gpu_temp_ = 0;
    double last_gpu_power_ = 0.0;
    bool have_gpu_ = false;
    int last_cpu_temp_ = 0;

    bool logged_gpu_mode_ = false;
    bool prev_gpu_active_ = false;
    bool prev_timeout_ = false;
    bool prev_gpu_guard_ = false;
    std::atomic<bool> cpu_fault_{false};
    std::atomic<bool> gpu_fault_{false};
    std::atomic<bool> ec_fault_{false};
    std::atomic<bool> sensor_fault_{false};
    // One-shot notice when RPM display was requested but the EC backend has no
    // RPM channel isolated from fan control (never spam on every sample/restart).
    std::atomic<bool> rpm_unsupported_logged_{false};
    int consecutive_cpu_temp_failures_ = 0;
    int consecutive_gpu_temp_failures_ = 0;
    // Wall-clock anchors for the last good temperature. The failure-count limit
    // alone stretches with interval_sec; these cap how long a frozen reading may
    // steer a fan regardless of the configured sample period.
    std::chrono::steady_clock::time_point last_cpu_good_{};
    std::chrono::steady_clock::time_point last_gpu_good_{};

    // Curve-mode hysteresis: the last temperature each fan's duty was computed
    // from, so a temperature that wobbles by less than transition_c does not
    // make the fan chase it. The source curve pointer is tracked per fan so
    // switching fan 2 between the GPU and CPU curve starts a fresh hysteresis
    // state instead of reusing a target computed from the other curve.
    const FanCurve* curve_src_[2] = {nullptr, nullptr};
    bool curve_safety_active_[2] = {false, false};
    int last_curve_temp_[2] = {0, 0};
    bool have_curve_temp_[2] = {false, false};
    // Target last produced by the curve. Inside the hysteresis band the fan keeps
    // moving toward this value instead of freezing at its current duty.
    int curve_target_[2] = {0, 0};
    bool have_curve_target_[2] = {false, false};
    // Upward confirmation state: a temperature rise must persist for
    // up_confirm_sec before the curve target is allowed to increase. Safety
    // temperature, downward changes and a curve-source switch bypass it.
    bool curve_up_pending_[2] = {false, false};
    std::chrono::steady_clock::time_point curve_up_since_[2]{};

    // Monotonic ns until which nvidia-smi is skipped so the dGPU can power down.
    std::optional<std::uint64_t> pause_until_ns_;
    // nvidia-smi --query-compute-apps is much more expensive than an NVML meter
    // read. Only check for clients on this cadence while the GPU stays idle.
    std::optional<std::uint64_t> last_gpu_clients_check_ns_;

    FanPolicy fan_policy_;
    std::vector<std::jthread> threads_;
};

} // namespace cfc
