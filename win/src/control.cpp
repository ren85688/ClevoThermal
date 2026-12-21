#include "control.hpp"

#include "control_law.hpp"
#include "log.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <thread>

namespace cfc {
namespace {

using namespace std::chrono_literals;

// Startup speed: the EC cannot be asked for its current duty, so the software
// picks one. 20% matches the Linux build and the old v2 default.
constexpr int kInitialSpeed = 20;

// Process-list queries spawn nvidia-smi even when NVML supplies the GPU meter.
// While the GPU remains cool and idle, checking every 5 s is frequent enough to
// notice a new client without paying for a child process on every sample.
constexpr std::uint64_t kGpuClientsCheckIntervalNs = 5'000'000'000ULL;

std::uint64_t monotonic_ns() {
    return static_cast<std::uint64_t>(
        std::chrono::duration_cast<std::chrono::nanoseconds>(
            std::chrono::steady_clock::now().time_since_epoch())
            .count());
}

} // namespace

Control::Control(const Config& cfg, IEc& ec, ISensors& sensors, const Curves* curves)
    : cfg_(cfg), ec_(ec), sensors_(sensors), curves_(curves) {
    snap_.fans[0].params = &cfg_.cpu;
    snap_.fans[1].params = &cfg_.gpu_cpu_only;
}

bool Control::probe(std::string* err) {
    if (!sensors_.open(err))
        return false;

    // Driving fans without a reliable temperature is not safe, so a missing
    // sensor is fatal rather than "run with zero".
    if (!sensors_.cpu_temp_c()) {
        if (err)
            *err = "CPU temperature is unavailable; refusing to control the fans";
        return false;
    }
    // The curve mode only needs temperatures; the package energy counter is
    // used by the power-based law and by the power display. A driverless
    // temperature source (EC via WMI) has no MSR, so the counter is optional
    // when the curve is in charge.
    const bool curve_mode = curves_ != nullptr && curves_->enabled;
    if (!curve_mode && !sensors_.cpu_energy_uj()) {
        if (err)
            *err = "CPU package energy counter is unavailable; refusing to control the fans";
        return false;
    }
    return true;
}

void Control::start() {
    threads_.emplace_back([this](std::stop_token s) { sampler_loop(s); });
    threads_.emplace_back([this](std::stop_token s) { fan_loop(s, 1); });
    threads_.emplace_back([this](std::stop_token s) { fan_loop(s, 2); });
}

void Control::stop() {
    for (auto& t : threads_)
        t.request_stop();
    // Request stop above wakes stop-token waits; the explicit notifies also cover
    // any wait racing with the request.
    data_cv_.notify_all();
    sampler_cv_.notify_all();
    for (auto& t : threads_) {
        if (t.joinable())
            t.join();
    }
    threads_.clear();
}

Snapshot Control::snapshot() const {
    std::lock_guard lock(mu_);
    return snap_;
}

bool Control::gpu_present() const { return sensors_.gpu_present(); }

void Control::sampler_loop(std::stop_token stop) {
    const auto cpu_window = static_cast<std::size_t>(cfg_.cpu.power_sample_count);
    const auto cpu_only_window = static_cast<std::size_t>(cfg_.gpu_cpu_only.power_sample_count);
    const auto gpu_window = static_cast<std::size_t>(cfg_.gpu.power_sample_count);

    const bool curve_mode = curves_ != nullptr && curves_->enabled;

    // Curve mode has its own sampling period (curve.toml "interval", default
    // 2 s) and can skip the expensive detail reads entirely: without RPM and
    // package energy there is no EC traffic and no MSR read beyond temperature.
    const int sample_ms =
        (curve_mode && curves_->interval_sec > 0) ? curves_->interval_sec * 1000
                                                  : cfg_.hw_detect_interval_ms;
    // RPM and package power are independent readouts with independent costs:
    // RPM is four EC port transactions, power is one MSR. Hiding either stops
    // just that read. Outside curve mode the original law needs the power value.
    // RPM is display-only in both control modes. Respect the display switch even
    // when curve mode is disabled, as the original config-law path kept reading
    // both tachometers unconditionally.
    const bool want_rpm = curves_ != nullptr && curves_->show_rpm;
    const bool want_power = !curve_mode || curves_->show_power;

    // First read establishes the baseline; the first sample inside the loop only
    // refreshes it and must not enter the averaging window.
    std::optional<std::uint64_t> last_energy;
    if (want_power)
        last_energy = sensors_.cpu_energy_uj();
    auto last_tp = std::chrono::steady_clock::now();
    bool baseline_pending = want_power;

    while (!stop.stop_requested()) {
        {
            std::unique_lock lock(sampler_mu_);
            sampler_cv_.wait_for(lock, stop, std::chrono::milliseconds(sample_ms),
                                 [] { return false; });
        }
        if (stop.stop_requested())
            break;

        const auto now_tp = std::chrono::steady_clock::now();
        const std::uint64_t now_ns = monotonic_ns();

        if (baseline_pending) {
            if (auto energy = sensors_.cpu_energy_uj())
                last_energy = energy;
            last_tp = now_tp;
            baseline_pending = false;
            continue;
        }

        double cpu_power = 0.0;
        if (want_power) {
            if (auto energy = sensors_.cpu_energy_uj()) {
                if (last_energy && *energy >= *last_energy) {
                    const double delta_uj = static_cast<double>(*energy - *last_energy);
                    const double delta_ms =
                        std::chrono::duration<double, std::milli>(now_tp - last_tp).count();
                    if (delta_ms > 0.0)
                        cpu_power = delta_uj / delta_ms / 1000.0; // uJ/ms = mW, then W
                }
                last_energy = energy;
            }
        }
        last_tp = now_tp;

        int cpu_temp_now = last_cpu_temp_;
        if (auto t = sensors_.cpu_temp_c()) {
            last_cpu_temp_ = *t;
            cpu_temp_now = *t;
        }
        cpu_hist_.push(cpu_power);

        int rpm1 = -1;
        int rpm2 = -1;
        if (want_rpm && !ec_.read_rpms(&rpm1, &rpm2)) {
            rpm1 = -1;
            rpm2 = -1;
        }

        bool used_real_gpu = false;
        bool fresh_reading = false;
        bool timeout_now = false;
        int util = 0;

        if (sensors_.gpu_present()) {
            const bool pausing = pause_until_ns_.has_value() && now_ns < *pause_until_ns_;
            if (!pausing && pause_until_ns_) {
                pause_until_ns_.reset();
                log("GPU idle window over: resuming nvidia-smi polling");
            }

            if (pausing) {
                // The pause exists to let the dGPU power down, and on Windows any
                // nvidia-smi call wakes it again: there is no cheap equivalent of
                // the Linux runtime_status read. So fan 2 temporarily follows the
                // CPU-only table instead of steering on a frozen GPU reading.
                used_real_gpu = false;
            } else {
                GpuMeter m{};
                const auto st = sensors_.gpu_meter(&m);
                if (st == QueryStatus::Ok) {
                    last_gpu_temp_ = m.temp_c;
                    last_gpu_power_ = m.power_w;
                    have_gpu_ = true;
                    fresh_reading = true;
                    util = m.util_pct;
                } else if (st == QueryStatus::Timeout) {
                    // A timeout is a late reading, not a broken one: this cycle
                    // reuses the last good values.
                    timeout_now = true;
                    if (have_gpu_)
                        fresh_reading = true;
                } else {
                    debug("nvidia-smi query failed; keeping last reading");
                }
                used_real_gpu = have_gpu_;

                // A hot or busy GPU cannot be about to idle, so the process query
                // is skipped in those cases.
                const bool clients_due =
                    !last_gpu_clients_check_ns_ ||
                    now_ns - *last_gpu_clients_check_ns_ >= kGpuClientsCheckIntervalNs;
                if (used_real_gpu && cfg_.gpu_detect.enabled &&
                    last_gpu_temp_ < cfg_.gpu_detect.sleep_temp && util == 0 && clients_due) {
                    last_gpu_clients_check_ns_ = now_ns;
                    GpuProcList procs{};
                    const auto pst = sensors_.gpu_clients(cfg_.gpu_detect.proc_exclude, &procs);
                    if (pst == QueryStatus::Timeout) {
                        timeout_now = true;
                    } else if (pst == QueryStatus::Ok && !procs.unidentified && !procs.in_use) {
                        pause_until_ns_ =
                            now_ns + static_cast<std::uint64_t>(cfg_.gpu_detect.delay_ms) * 1000000ULL;
                        logf("GPU has no client processes: pausing nvidia-smi for {} s",
                             cfg_.gpu_detect.delay_ms / 1000);
                        used_real_gpu = false;
                    }
                }
            }
        }

        if (used_real_gpu && fresh_reading)
            gpu_hist_.push(last_gpu_power_);
        else if (!used_real_gpu)
            gpu_hist_.clear();

        if (!logged_gpu_mode_ || used_real_gpu != prev_gpu_active_) {
            log(used_real_gpu ? "GPU fan mode: GPU+CPU (dGPU active)"
                              : "GPU fan mode: CPU-only (dGPU idle)");
            logged_gpu_mode_ = true;
            prev_gpu_active_ = used_real_gpu;
        }

        if (timeout_now != prev_timeout_) {
            if (timeout_now)
                errorf("nvidia-smi exceeded the {} s timeout; GPU data falls back to the last "
                       "good reading this cycle",
                       kNvidiaSmiTimeoutMs / 1000);
            else
                log("nvidia-smi responding again");
            prev_timeout_ = timeout_now;
        }

        Snapshot next;
        next.gpu_mode = used_real_gpu;
        next.gpu_present = sensors_.gpu_present();

        next.fans[0].temp = cpu_temp_now;
        next.fans[0].avg_power = cpu_hist_.average_tail(cpu_window);
        next.fans[0].params = &cfg_.cpu;
        next.fans[0].rpm = rpm1;

        if (used_real_gpu) {
            next.fans[1].temp = last_gpu_temp_;
            next.fans[1].avg_power = gpu_hist_.average_tail(gpu_window);
            next.fans[1].params = &cfg_.gpu;
        } else {
            // CPU-only mode: fan 2 borrows the CPU values but is tuned by
            // [gpu_cpu_only], including that table's sample count.
            next.fans[1].temp = cpu_temp_now;
            next.fans[1].avg_power = cpu_hist_.average_tail(cpu_only_window);
            next.fans[1].params = &cfg_.gpu_cpu_only;
        }
        next.fans[1].rpm = rpm2;

        // Curve mode: hand each fan the table that applies to it. Fan 2 follows
        // the GPU curve while the dGPU drives it and the CPU curve when it is in
        // CPU-only mode, so a machine without a dGPU still has a sensible curve.
        const bool curve_mode = curves_ != nullptr && curves_->enabled;
        if (curve_mode) {
            next.fans[0].curve = &curves_->cpu;
            next.fans[0].curve_target = curves_->cpu.speed_at(cpu_temp_now);
            next.fans[1].curve = used_real_gpu ? &curves_->gpu : &curves_->cpu;
            next.fans[1].curve_target = next.fans[1].curve->speed_at(next.fans[1].temp);
        }

        {
            std::lock_guard lock(mu_);
            // The fan threads own speed; keep what they last wrote.
            next.fans[0].speed = snap_.fans[0].speed;
            next.fans[1].speed = snap_.fans[1].speed;
            snap_ = next;
            ++snapshot_seq_;
        }
        data_cv_.notify_all();
    }
}

void Control::fan_loop(std::stop_token stop, int fan) {
    const int index = fan - 1;
    int cur_speed = 0;
    std::uint64_t seen_seq = 0;
    {
        std::lock_guard lock(mu_);
        cur_speed = std::min(kInitialSpeed, snap_.fans[index].params->max_speed);
        // If the sampler already published before this thread started, treat that
        // snapshot as new instead of sleeping for an entire sample period.
        seen_seq = snapshot_seq_ > 0 ? snapshot_seq_ - 1 : 0;
    }

    if (ec_.set_speed(fan, cur_speed) != 0) {
        errorf("fan {}: cannot apply the initial speed; fan thread stopped", fan);
        return;
    }
    {
        std::lock_guard lock(mu_);
        snap_.fans[index].speed = cur_speed;
    }

    auto last_tick = std::chrono::steady_clock::now();
    // Set after a failed EC write: retrying immediately would collide with the
    // ACPI EC driver while it is resetting the controller.
    auto write_pause_until = std::chrono::steady_clock::time_point{};
    // Set only when the next control step needs a timer (a curve ramp, a pending
    // retry, or the original config law). A curve fan that has reached its target
    // is idle here and waits exclusively for the next temperature snapshot.
    std::optional<std::chrono::milliseconds> periodic_wait;

    while (!stop.stop_requested()) {
        FanInput in;
        bool woken_by_sample = false;
        const bool had_periodic_wait = periodic_wait.has_value();
        {
            std::unique_lock lock(mu_);
            const auto new_sample = [&] { return snapshot_seq_ != seen_seq; };
            if (periodic_wait)
                data_cv_.wait_for(lock, stop, *periodic_wait, new_sample);
            else
                data_cv_.wait(lock, stop, new_sample);
            if (stop.stop_requested())
                break;
            woken_by_sample = snapshot_seq_ != seen_seq;
            seen_seq = snapshot_seq_;
            in = snap_.fans[index];
        }

        const auto now = std::chrono::steady_clock::now();
        // Do not credit an idle wait at a stable curve target toward the next
        // ramp: otherwise a 2 s sample period would turn a 10 %/s limit into a
        // 20% instant jump when a new temperature finally asks for more speed.
        if (woken_by_sample && !had_periodic_wait)
            last_tick = now;
        const double dt =
            std::clamp(std::chrono::duration<double>(now - last_tick).count(), 0.05, 5.0);
        last_tick = now;

        const FanParams& p = *in.params;
        // max_speed is a hard ceiling. A floor above it is possible in a
        // hand-written config; the ceiling wins so clamp() never gets low > high.
        const int max_speed = p.max_speed;
        int target = cur_speed;
        int desired = cur_speed;

        if (in.curve != nullptr) {
            // Curve mode: the temperature selects the duty directly. The slew
            // rate is time-based (%/s) and comes from curve.toml rather than
            // config.toml ctrl_step: ctrl_step is tuned for the original law and
            // made a 60% jump take half a minute. safety_temp jumps to 100%
            // without any limiting.
            const int hysteresis = curves_->transition_c;
            const bool safety = in.temp >= in.curve->safety_temp;
            const bool big_enough = !have_curve_temp_[index] || hysteresis == 0 ||
                                    std::abs(in.temp - last_curve_temp_[index]) >= hysteresis;

            if (safety || big_enough) {
                target = safety ? 100 : in.curve->speed_at(in.temp);
                last_curve_temp_[index] = in.temp;
                have_curve_temp_[index] = true;
                curve_target_[index] = target;
                have_curve_target_[index] = true;
            } else if (have_curve_target_[index]) {
                // Inside the hysteresis band: keep moving toward the target the
                // curve produced last time. Freezing at the current duty here was
                // a bug: the fan stopped after one step until the temperature
                // moved by another whole transition band.
                target = curve_target_[index];
            }

            desired = std::clamp(target, 0, max_speed);
            target = desired;
            if (!safety && curves_->rate_limit)
                target = slew_step(cur_speed, target, curves_->up_rate, curves_->down_rate, dt);

            if (target != cur_speed)
                debugf("fan {}: {} -> {} curve-driven (temp {}, safety {}, dt {:.2f}s)", fan,
                       cur_speed, target, in.temp, in.curve->safety_temp, dt);
        } else {
            const int min_speed =
                std::min(lookup_min_speed(p.min_speed_list, in.avg_power), max_speed);

            if (cur_speed < min_speed) {
                // Rule 1: never sit below the current allowed floor.
                target = std::min(cur_speed + p.step, min_speed);
                debugf("fan {}: {} -> {} min-driven (temp {}, pwr {:.1f}, min {}, max {})", fan,
                       cur_speed, target, in.temp, in.avg_power, min_speed, max_speed);
            } else {
                // Rule 2: move toward the target temperature band.
                if (in.temp > p.target_temp + p.temp_offset)
                    target = cur_speed + p.step;
                else if (in.temp < p.target_temp - p.temp_offset)
                    target = cur_speed - p.step;
                target = std::clamp(target, min_speed, max_speed);

                if (target != cur_speed) {
                    const int delta = target - cur_speed;
                    debugf("fan {}: {} -> {} {}{} temp-driven (temp {}, pwr {:.1f}, min {}, max {})",
                           fan, cur_speed, target, delta > 0 ? "+" : "-", std::abs(delta), in.temp,
                           in.avg_power, min_speed, max_speed);
                }
            }
        }

        if (target != cur_speed && now >= write_pause_until) {
            // Only advance the applied speed after the EC accepted the write.
            // If ACPI is resetting the EC, hammering it with retries makes the
            // outage longer; back off for a second and try the same target again.
            if (ec_.set_speed(fan, target) == 0) {
                cur_speed = target;
            } else {
                write_pause_until = std::chrono::steady_clock::now() + std::chrono::seconds(1);
                errorf("fan {}: EC write failed, backing off 1 s (temp {})", fan, in.temp);
            }
        }

        {
            std::lock_guard lock(mu_);
            snap_.fans[index].speed = cur_speed;
        }

        if (in.curve != nullptr) {
            if (desired == cur_speed) {
                periodic_wait.reset();
            } else if (now < write_pause_until) {
                periodic_wait = std::max(
                    std::chrono::ceil<std::chrono::milliseconds>(write_pause_until - now),
                    std::chrono::milliseconds(1));
            } else {
                // Continue a slew-limited ramp at tick_ms without needing a new
                // temperature sample; a new sample still wakes the wait early.
                periodic_wait = std::chrono::milliseconds(curves_->tick_ms);
            }
        } else {
            // The original law is incremental and is not time-based like curve
            // slew; keep its configured cadence even when the snapshot is old.
            periodic_wait = std::chrono::milliseconds(std::max(p.interval_ms, 1));
        }
    }
}

} // namespace cfc
