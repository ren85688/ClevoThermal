#pragma once

#include "config.hpp"
#include "control_law.hpp"
#include "curve.hpp"
#include "ec.hpp"
#include "sensors.hpp"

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
    double avg_power = 0.0; // W, averaged over power_sample_count samples
    const FanParams* params = nullptr;
    int speed = 0; // percent, last duty written
    int rpm = 0;   // measured
    int base_target = 0; // unassisted/unforced target; feeds Fan Assist, not its output
    bool write_error = false; // last EC write failed and no later write has succeeded

    // Curve mode (curve.toml): the temperature -> speed table that applies to
    // this fan, and the duty it selects right now. curve is null when the curve
    // is disabled, in which case the config.toml control law runs instead.
    const FanCurve* curve = nullptr;
    int curve_target = -1;
};

struct Snapshot {
    FanInput fans[2];        // index 0 = fan 1 (CPU), 1 = fan 2 (GPU)
    bool gpu_mode = false;   // fan 2 is following the dGPU
    bool gpu_present = false;
    PolicyOutput policy;     // evaluated once per sampler snapshot
};

class Control {
public:
    Control(const Config& cfg, IEc& ec, ISensors& sensors, const Curves* curves);

    // Opens the CPU sensors. Called before any worker starts; false is fatal.
    bool probe(std::string* err);
    // Checks whether a proposed mode can be controlled safely with the already
    // opened sensors. Config-law mode needs the CPU package energy counter.
    bool validate_mode(bool curve_enabled, std::string* err);

    // Carry cached display values and last applied duties across a hot config
    // update. Call only while stopped and before start().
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
    bool gpu_present() const;

private:
    void sampler_loop(std::stop_token stop, bool sample_now);
    void fan_loop(std::stop_token stop, int fan);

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
    std::condition_variable_any data_cv_;
    bool seeded_ = false;

    // The sampler's timer has its own lock; it never holds mu_ while sleeping.
    std::mutex sampler_mu_;
    std::condition_variable_any sampler_cv_;

    PowerHistory cpu_hist_;
    PowerHistory gpu_hist_;

    int last_gpu_temp_ = 0;
    double last_gpu_power_ = 0.0;
    bool have_gpu_ = false;
    int last_cpu_temp_ = 0;
    bool energy_counter_available_ = false;

    bool logged_gpu_mode_ = false;
    bool prev_gpu_active_ = false;
    bool prev_timeout_ = false;

    // Curve-mode hysteresis: the last temperature each fan's duty was computed
    // from, so a temperature that wobbles by less than transition_c does not
    // make the fan chase it.
    int last_curve_temp_[2] = {0, 0};
    bool have_curve_temp_[2] = {false, false};
    // Target last produced by the curve. Inside the hysteresis band the fan keeps
    // moving toward this value instead of freezing at its current duty.
    int curve_target_[2] = {0, 0};
    bool have_curve_target_[2] = {false, false};

    // Monotonic ns until which nvidia-smi is skipped so the dGPU can power down.
    std::optional<std::uint64_t> pause_until_ns_;
    // nvidia-smi --query-compute-apps is much more expensive than an NVML meter
    // read. Only check for clients on this cadence while the GPU stays idle.
    std::optional<std::uint64_t> last_gpu_clients_check_ns_;

    FanPolicy fan_policy_;
    std::vector<std::jthread> threads_;
};

} // namespace cfc
