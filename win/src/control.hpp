#pragma once

#include "config.hpp"
#include "curve.hpp"
#include "ec.hpp"
#include "sensors.hpp"

#include <condition_variable>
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
};

class Control {
public:
    Control(const Config& cfg, IEc& ec, ISensors& sensors, const Curves* curves);

    // Opens the CPU sensors. Called before any worker starts; false is fatal.
    bool probe(std::string* err);

    void start();
    void stop();

    Snapshot snapshot() const;
    bool gpu_present() const;

private:
    void sampler_loop(std::stop_token stop);
    void fan_loop(std::stop_token stop, int fan);

    const Config& cfg_;
    IEc& ec_;
    ISensors& sensors_;
    const Curves* curves_;

    mutable std::mutex mu_;
    Snapshot snap_;

    // Separate lock for the period wait: a fan thread must not hold the lock
    // that guards snap_ while it sleeps.
    std::mutex wait_mu_;
    std::condition_variable_any wait_cv_;

    std::vector<double> cpu_hist_;
    std::vector<double> gpu_hist_;

    int last_gpu_temp_ = 0;
    double last_gpu_power_ = 0.0;
    bool have_gpu_ = false;
    int last_cpu_temp_ = 0;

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

    std::vector<std::jthread> threads_;
};

} // namespace cfc
