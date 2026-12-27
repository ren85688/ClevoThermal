#include "control.hpp"

#include "control_law.hpp"
#include "ec_timeout.hpp"
#include "log.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <thread>

namespace cfc {
namespace {

using namespace std::chrono_literals;

// Startup GPU preflight is bounded by the nvidia-smi child timeout plus a
// small scheduling margin. While it is in progress no fan thread is running,
// so the EC keeps controlling the fans with its current mode/duty.
constexpr auto kStartupGpuReadTimeout =
    std::chrono::milliseconds(kNvidiaSmiTimeoutMs + 500);
// Power is display-only now; average the newest optional readings.
constexpr std::size_t kPowerDisplaySamples = kMaxPowerSamples;
// Keep the last good reading through brief sensor glitches, but never steer the
// fans on a frozen CPU temperature indefinitely.
constexpr int kCpuTempFailureLimit = 3;
constexpr int kGpuTempFailureLimit = 3;
// Upper bound on how long a stale temperature may keep steering a fan. With a
// 2 s interval the 3-failure rule trips first (~6 s); with a long sample period
// this wall-clock cap stops the fan from running on a minutes-old reading.
constexpr auto kTempFreezeLimit = std::chrono::seconds(8);
// Display-only power readings outside this range are treated as a counter or
// scheduling glitch and never enter the averaging window.
constexpr double kMaxPlausibleCpuPowerW = 500.0;
// Display-only auxiliary caches (RPM) may briefly cover a slow read, but never
// present an unboundedly old value as current.
constexpr auto kAuxCacheMaxAge = std::chrono::seconds(10);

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
    const auto cpu_temp = sensors_.cpu_temp_c();
    if (!cpu_temp) {
        if (err)
            *err = "CPU temperature is unavailable; refusing to control the fans";
        return false;
    }
    last_cpu_temp_ = *cpu_temp;
    last_cpu_good_ = std::chrono::steady_clock::now();
    return true;
}

void Control::seed_snapshot(const Snapshot& previous) {
    std::lock_guard lock(mu_);
    snap_ = previous;
    // Policy latches belong to the old configuration; the first immediate
    // sample re-evaluates them against the new settings and current readings.
    snap_.policy = {};
    snap_.cpu_temp_fault = false;
    snap_.gpu_temp_fault = false;
    snap_.ec_unresponsive = false;
    snap_.ec_fault_reason = EcFault::None;
    snap_.sensor_unresponsive = false;
    snap_.auto_restore_failed = false;
    snap_.fans[0].params = &cfg_.cpu;
    snap_.fans[1].params = snap_.gpu_mode ? &cfg_.gpu : &cfg_.gpu_cpu_only;
    for (auto& fan : snap_.fans) {
        if (fan.params->max_speed >= 0 && fan.speed > fan.params->max_speed)
            fan.speed = fan.params->max_speed;
        fan.base_target = fan.speed;
        // Fan-write failure and curve selection belong to the old lifecycle; the
        // fan threads clear/repopulate them on their first cycle.
        fan.write_error = false;
        fan.curve = nullptr;
        fan.curve_target = -1;
        fan.conservative_full = false;
    }
    // Keep snap_.fans[0].temp / fans[1].temp as the initial UI display cache,
    // but never turn the old snapshot into this instance's control-time
    // temperature source:
    // - probe() already read the current CPU temperature and stamped it with
    //   last_cpu_good_; overwriting those fields with the old Snapshot would
    //   pair a stale reading with probe()'s fresh timestamp.
    // - No GPU meter read has succeeded in this lifecycle yet. Leave have_gpu_
    //   and last_gpu_good_ empty so a failed first GPU read enters the 100%
    //   conservative guard instead of steering fan 2 from the old reading.
    last_gpu_temp_ = 0;
    last_gpu_power_ = 0.0;
    have_gpu_ = false;
    last_gpu_good_ = {};
    consecutive_cpu_temp_failures_ = 0;
    consecutive_gpu_temp_failures_ = 0;
    seeded_ = true;
}

void Control::prepare_for_curves_update(const FanAssistConfig& previous_assist,
                                        bool rearm_force_cooling) {
    for (int i = 0; i < 2; ++i) {
        curve_src_[i] = nullptr;
        curve_safety_active_[i] = false;
        have_curve_temp_[i] = false;
        have_curve_target_[i] = false;
        curve_up_pending_[i] = false;
    }
    // A settings update is not a new sensor reading. Preserve fault streaks
    // and the actual timestamps so repeatedly editing curves cannot extend
    // the lifetime of cached temperature data.
    std::lock_guard lock(mu_);
    const bool assist_enabled = curves_ && curves_->fan_assist.enabled;
    if (!assist_enabled || !(previous_assist == curves_->fan_assist)) {
        fan_policy_.reset_assist();
        snap_.policy.assist_add[0] = 0;
        snap_.policy.assist_add[1] = 0;
        snap_.policy.assist_active[0] = false;
        snap_.policy.assist_active[1] = false;
    }
    const bool force_enabled = curves_ && curves_->force_cooling.enabled;
    if (rearm_force_cooling) {
        // A finished/cancelled request remains enabled=true in the running
        // snapshot until the UI persists the off state. A new click is a new
        // manual request even when both the old runtime flag and the new config
        // read true, so explicitly clear the completed latch before re-checking.
        fan_policy_.reset_force_cooling();
        snap_.policy.force_cooling = false;
        snap_.policy.force_cooling_finished = false;
    }
    const bool keep_force =
        force_enabled && (snap_.policy.force_cooling || snap_.policy.force_cooling_finished);
    if (!keep_force)
        fan_policy_.reset_force_cooling();
    if (!force_enabled) {
        snap_.policy.force_cooling = false;
        snap_.policy.force_cooling_finished = false;
    }
    seeded_ = true;
}

void Control::prime_startup_gpu() {
    // Keep the fans under the EC's existing control until the first usable GPU
    // reading is available. Only asynchronous backends need this preflight;
    // lightweight synchronous backends answer inside the sampler's immediate
    // first sample (and the fan threads wait for that snapshot before writing).
    if (have_gpu_ || sensors_.gpu_presence() == GpuPresence::Absent)
        return;
    IAuxSensorPoller* const aux = dynamic_cast<IAuxSensorPoller*>(&sensors_);
    if (!aux)
        return;

    const AuxStartStatus started = aux->start_gpu_meter();
    if (started == AuxStartStatus::Unavailable) {
        log("GPU startup temperature preflight could not start a meter query");
        return;
    }
    // Busy means an earlier request is still in flight and can be polled here.

    const auto deadline = std::chrono::steady_clock::now() + kStartupGpuReadTimeout;
    GpuMeter meter{};
    for (;;) {
        const AuxPollStatus status = aux->poll_gpu_meter(&meter);
        if (status == AuxPollStatus::Ok) {
            last_gpu_temp_ = meter.temp_c;
            last_gpu_power_ = meter.power_w;
            have_gpu_ = true;
            last_gpu_good_ = std::chrono::steady_clock::now();
            consecutive_gpu_temp_failures_ = 0;
            logf("GPU startup temperature preflight ready ({} C); starting fan takeover",
                 last_gpu_temp_);
            return;
        }
        if (status != AuxPollStatus::Pending) {
            // Failed, Timeout, or no request in flight: take over with the
            // existing conservative GPU guard as the failure fallback.
            log("GPU startup temperature preflight failed; starting control without a GPU reading");
            return;
        }
        if (std::chrono::steady_clock::now() >= deadline) {
            logf("GPU startup temperature preflight timed out after {} ms; starting control "
                 "without a GPU reading",
                 kStartupGpuReadTimeout.count());
            return;
        }
        std::this_thread::sleep_for(10ms);
    }
}

void Control::start(bool sample_now) {
    // Idempotent: a repeated start() (e.g. Reload racing the first start) must
    // not create a second sampler/fan worker set for the same Control.
    if (!threads_.empty())
        return;
    // No fan thread (and therefore no EC duty write) exists until the required
    // startup data is available. The sampler runs independently and publishes
    // the complete first snapshot; fan threads only take over after that.
    prime_startup_gpu();
    {
        std::lock_guard lock(mu_);
        start_snapshot_seq_ = snapshot_seq_;
    }
    fan_exits_.store(0, std::memory_order_release);
    threads_.emplace_back(
        [this, sample_now](std::stop_token s) { sampler_loop(s, sample_now); });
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

std::uint64_t Control::snapshot_sequence() const {
    std::lock_guard lock(mu_);
    return snapshot_seq_;
}

void Control::halt_for_sensor_fault(bool cpu, const char* sensor, int failures) {
    if (cpu)
        cpu_fault_.store(true, std::memory_order_release);
    else
        gpu_fault_.store(true, std::memory_order_release);
    {
        std::lock_guard lock(mu_);
        if (cpu)
            snap_.cpu_temp_fault = true;
        else
            snap_.gpu_temp_fault = true;
        snap_.policy = {};
        ++snapshot_seq_;
    }
    data_cv_.notify_all();

    // Wait for both fan threads to acknowledge exit. If one is blocked in an EC
    // transaction, say so explicitly and keep waiting: setting auto before that
    // write returns could leave the hardware on the stale manual target.
    const auto started = std::chrono::steady_clock::now();
    int warnings = 0;
    while (fan_exits_.load(std::memory_order_acquire) < 2) {
        const auto elapsed = std::chrono::steady_clock::now() - started;
        if (elapsed >= std::chrono::milliseconds(2500) * (warnings + 1)) {
            ++warnings;
            errorf("{} fault: waiting for fan threads to finish in-flight writes before final EC auto "
                   "(fan exits {}/2, {} ms elapsed)",
                   sensor, fan_exits_.load(std::memory_order_acquire),
                   static_cast<long long>(
                       std::chrono::duration_cast<std::chrono::milliseconds>(elapsed).count()));
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }

    bool all_ok = true;
    bool any_unconfirmed = false;
    bool any_hard_failure = false;
    for (int fan = 1; fan <= 2; ++fan) {
        int result = -1;
        for (int attempt = 1; attempt <= 3; ++attempt) {
            result = ec_.set_auto(fan);
            // kEcAutoInferred only means the duty moved away from the manual
            // value; without a direct Auto/Manual state field a retry cannot
            // turn that into direct confirmation, so do not loop on it.
            if (result == 0 || result == kEcAutoInferred)
                break;
            if (attempt < 3)
                std::this_thread::sleep_for(std::chrono::milliseconds(100));
        }
        if (result != 0) {
            all_ok = false;
            if (result == kEcAutoInferred) {
                any_unconfirmed = true;
                errorf("{} fault: fan {} EC auto hand-back is only INFERRED from a duty change "
                       "({}), not directly confirmed; firmware Auto mode may not be active",
                       sensor, fan, auto_hand_back_state_name(ec_.auto_hand_back_state(fan)));
            } else if (result == kEcAutoUnconfirmed) {
                any_unconfirmed = true;
                errorf("{} fault: fan {} EC auto hand-back is UNCONFIRMED after up to 3 attempts "
                       "({}); firmware Auto mode may not be active",
                       sensor, fan, auto_hand_back_state_name(ec_.auto_hand_back_state(fan)));
            } else {
                any_hard_failure = true;
                errorf("{} fault: fan {} could not be restored to EC auto after up to 3 attempts ({})",
                       sensor, fan, auto_hand_back_state_name(ec_.auto_hand_back_state(fan)));
            }
        }
    }
    {
        std::lock_guard lock(mu_);
        snap_.auto_restore_failed = !all_ok;
        ++snapshot_seq_;
    }
    data_cv_.notify_all();
    if (all_ok) {
        errorf("{} failed {} consecutive reads; software fan control halted and both fans "
               "restored to EC auto",
               sensor, failures);
    } else if (any_hard_failure) {
        errorf("{} failed {} consecutive reads; software fan control halted but EC auto "
               "restore FAILED for at least one fan",
               sensor, failures);
    } else if (any_unconfirmed) {
        errorf("{} failed {} consecutive reads; software fan control halted but EC auto restore "
               "could not be confirmed for at least one fan (may still be manual)",
               sensor, failures);
    }
}

void Control::latch_ec_unresponsive() {
    // The reason must come from the backend, not be assumed: a WMI duty
    // readback mismatch or a rejected write is not an EC timeout.
    const EcFault kind = ec_.fault_kind();
    const bool first = !ec_fault_.exchange(true, std::memory_order_acq_rel);
    {
        std::lock_guard lock(mu_);
        snap_.ec_unresponsive = true;
        snap_.ec_fault_reason = kind;
        snap_.policy = {};
        ++snapshot_seq_;
    }
    data_cv_.notify_all();
    if (!first)
        return;
    switch (kind) {
    case EcFault::Timeout:
        errorf("EC backend is unresponsive after an operation timeout; software control halted, "
               "hardware state is uncertain");
        break;
    case EcFault::VerifyMismatch:
        errorf("EC backend did not follow the written fan duty (duty readback mismatch); "
               "software control halted, handing fans back to EC auto");
        break;
    case EcFault::ReadbackFailed:
        errorf("EC fan duty readback failed repeatedly; software control halted, "
               "handing fans back to EC auto");
        break;
    case EcFault::WriteFailed:
        errorf("EC rejected fan duty writes repeatedly; software control halted, "
               "handing fans back to EC auto");
        break;
    case EcFault::None:
    default:
        errorf("EC backend is unresponsive; software control halted, hardware state is uncertain");
        break;
    }
}

void Control::latch_sensor_unresponsive() {
    const bool first = !sensor_fault_.exchange(true, std::memory_order_acq_rel);
    {
        std::lock_guard lock(mu_);
        snap_.sensor_unresponsive = true;
        snap_.policy = {};
        ++snapshot_seq_;
    }
    data_cv_.notify_all();
    if (first)
        errorf("sensor backend became unresponsive after an operation timeout; software control "
               "halted");
}

void Control::sampler_loop(std::stop_token stop, bool sample_now) {
    // There is one control law now: curve.toml supplies both the period and the
    // targets. RPM and package power are optional display readouts with
    // independent costs; hiding either stops just that read.
    // Keep the physical safety sampling cadence bounded even when an older
    // configuration requests a longer display/control period.
    const int sample_ms = std::min(curves_->interval_sec * 1000, 2000);
    // RPM and package power are independent display readouts with independent
    // costs; hiding either stops just that read. A backend without an RPM
    // channel isolated from fan control (WMI shares its single transport with
    // duty writes) is treated as "RPM unavailable": never start a poll, show
    // "--" (-1) and keep the control transport exclusively for fan control.
    const bool rpm_requested = curves_->show_rpm;
    const bool want_rpm = rpm_requested && ec_.supports_rpm();
    const bool want_power = curves_->show_power;
    if (rpm_requested && !want_rpm &&
        !rpm_unsupported_logged_.exchange(true, std::memory_order_acq_rel)) {
        logf("EC backend {} does not provide an RPM channel isolated from fan control; "
             "RPM display is unavailable (showing --)",
             ec_.backend());
    }

    // Production sensors/EC are wrapped by make_timed_sensors()/make_timed_ec(),
    // which implement non-blocking auxiliary polling. The sampler never waits
    // for an energy, GPU or tachometer query: it reads CPU temperature first,
    // kicks/polls auxiliary work each tick, and uses timestamped caches while a
    // query is in flight. Lightweight stand-ins without the async seam keep the
    // direct synchronous path (they have no blocking/timing behavior).
    IAuxSensorPoller* const aux = dynamic_cast<IAuxSensorPoller*>(&sensors_);
    IAsyncRpmEc* const async_rpm = dynamic_cast<IAsyncRpmEc*>(&ec_);

    // First read establishes the baseline; the first sample inside the loop only
    // refreshes it and must not enter the averaging window. Each sample is
    // stamped at the midpoint of its two energy reads, matching the interval the
    // energy delta actually covers even when an MSR read is delayed.
    std::optional<std::uint64_t> last_energy;
    std::chrono::steady_clock::time_point last_energy_mid{};
    if (want_power && !aux) {
        const auto t0 = std::chrono::steady_clock::now();
        last_energy = sensors_.cpu_energy_uj();
        const auto t1 = std::chrono::steady_clock::now();
        last_energy_mid = t0 + (t1 - t0) / 2;
    }
    bool power_baseline_primed = false;
    bool energy_request_started = false;
    std::chrono::steady_clock::time_point energy_started_at{};

    // Timestamped auxiliary caches. They are sampler-thread local state and are
    // bounded by kAuxCacheMaxAge / kTempFreezeLimit; a pending or timed-out
    // query can use them only while they are fresh, and a completion always
    // carries its own request buffer (no older result can overwrite a newer one).
    int aux_rpm1 = -1;
    int aux_rpm2 = -1;
    bool aux_rpm_valid = false;
    std::chrono::steady_clock::time_point aux_rpm_at{};
    bool gpu_timed_out_recovering = false;
    int latest_gpu_util = 100;

    bool skip_wait = sample_now;

    while (!stop.stop_requested() && !halt_requested()) {
        if (!skip_wait) {
            {
                std::unique_lock lock(sampler_mu_);
                sampler_cv_.wait_for(lock, stop, std::chrono::milliseconds(sample_ms),
                                     [] { return false; });
            }
            if (stop.stop_requested())
                break;
            if (ec_fault_.load(std::memory_order_acquire))
                break;
            if (ec_.unresponsive()) {
                latch_ec_unresponsive();
                break;
            }
            if (sensors_.unresponsive()) {
                latch_sensor_unresponsive();
                break;
            }
        }
        skip_wait = false;

        const std::uint64_t now_ns = monotonic_ns();

        // ---- 1) CPU temperature first: highest priority -------------------
        // No auxiliary read (energy baseline, RPM, GPU meter or GPU process
        // query) may run before this or delay publishing the CPU snapshot.
        int cpu_temp_now = last_cpu_temp_;
        bool cpu_temp_fresh = false;
        const auto temp_read_at = std::chrono::steady_clock::now();
        if (auto t = sensors_.cpu_temp_c()) {
            last_cpu_temp_ = *t;
            cpu_temp_now = *t;
            cpu_temp_fresh = true;
            last_cpu_good_ = temp_read_at;
            consecutive_cpu_temp_failures_ = 0;
        } else {
            ++consecutive_cpu_temp_failures_;
            if (last_cpu_good_.time_since_epoch().count() != 0 &&
                temp_read_at - last_cpu_good_ >= kTempFreezeLimit)
                consecutive_cpu_temp_failures_ = kCpuTempFailureLimit;
        }
        if (sensors_.unresponsive()) {
            latch_sensor_unresponsive();
            break;
        }
        if (consecutive_cpu_temp_failures_ >= kCpuTempFailureLimit) {
            // A frozen last reading is fine for a brief glitch, never for an
            // indefinite fan decision. The shared helper stops steering, waits
            // for in-flight writes, then restores EC auto with retries.
            halt_for_sensor_fault(true, "CPU temperature", consecutive_cpu_temp_failures_);
            break;
        }

        // ---- 2) CPU energy / power display (display-only, asynchronous) ----
        bool have_cpu_power = false;
        double cpu_power = 0.0;
        if (!want_power) {
            cpu_hist_.clear();
            energy_request_started = false;
            if (aux) {
                std::optional<std::uint64_t> discard;
                (void)aux->poll_energy(&discard); // drain an old in-flight request
            }
        } else if (!aux) {
            const auto t0 = std::chrono::steady_clock::now();
            auto energy = sensors_.cpu_energy_uj();
            const auto t1 = std::chrono::steady_clock::now();
            if (energy) {
                const auto mid = t0 + (t1 - t0) / 2;
                if (!power_baseline_primed) {
                    // Baseline refresh from the first loop sample; has no
                    // predecessor to difference against.
                    power_baseline_primed = true;
                } else if (last_energy && *energy >= *last_energy) {
                    const double delta_uj = static_cast<double>(*energy - *last_energy);
                    const double delta_ms =
                        std::chrono::duration<double, std::milli>(mid - last_energy_mid).count();
                    const double power = delta_ms > 0.0 ? delta_uj / delta_ms / 1000.0 : 0.0;
                    const bool span_ok =
                        delta_ms >= 0.2 * static_cast<double>(sample_ms) &&
                        delta_ms <= 5.0 * static_cast<double>(sample_ms) + 2000.0;
                    if (span_ok && power >= 0.0 && power <= kMaxPlausibleCpuPowerW) {
                        cpu_power = power;
                        have_cpu_power = true;
                    }
                }
                last_energy = energy;
                last_energy_mid = mid;
            }
            if (have_cpu_power)
                cpu_hist_.push(cpu_power);
        } else {
            std::optional<std::uint64_t> energy;
            const auto pst = aux->poll_energy(&energy);
            if (pst == AuxPollStatus::Ok) {
                const auto done = std::chrono::steady_clock::now();
                if (energy) {
                    auto mid = done;
                    if (energy_request_started && energy_started_at.time_since_epoch().count() != 0)
                        mid = energy_started_at + (done - energy_started_at) / 2;
                    if (!power_baseline_primed) {
                        power_baseline_primed = true;
                    } else if (last_energy && *energy >= *last_energy) {
                        const double delta_uj = static_cast<double>(*energy - *last_energy);
                        const double delta_ms =
                            std::chrono::duration<double, std::milli>(mid - last_energy_mid).count();
                        const double power =
                            delta_ms > 0.0 ? delta_uj / delta_ms / 1000.0 : 0.0;
                        const bool span_ok =
                            delta_ms >= 0.2 * static_cast<double>(sample_ms) &&
                            delta_ms <= 5.0 * static_cast<double>(sample_ms) + 2000.0;
                        if (span_ok && power >= 0.0 && power <= kMaxPlausibleCpuPowerW) {
                            cpu_power = power;
                            have_cpu_power = true;
                        }
                    }
                    last_energy = energy;
                    last_energy_mid = mid;
                }
                energy_request_started = false;
            } else if (pst == AuxPollStatus::Timeout || pst == AuxPollStatus::Failed) {
                // Display-only: keep the last energy baseline so a later
                // reading can resume, but do not invent power from it.
                energy_request_started = false;
            }
            if (pst != AuxPollStatus::Pending) {
                const auto started = aux->start_energy();
                if (started == AuxStartStatus::Started) {
                    energy_started_at = std::chrono::steady_clock::now();
                    energy_request_started = true;
                }
            }
            if (have_cpu_power)
                cpu_hist_.push(cpu_power);
        }
        if (sensors_.unresponsive()) {
            latch_sensor_unresponsive();
            break;
        }

        // ---- 3) Fan RPM display (synchronous fallback / async poll) --------
        int rpm1 = -1;
        int rpm2 = -1;
        if (want_rpm && async_rpm) {
            int r1 = -1;
            int r2 = -1;
            const auto rst = async_rpm->poll_read_rpms(&r1, &r2);
            if (rst == AsyncRpmPoll::Ok) {
                aux_rpm1 = r1;
                aux_rpm2 = r2;
                aux_rpm_valid = true;
                aux_rpm_at = std::chrono::steady_clock::now();
            } else if (rst == AsyncRpmPoll::Failed || rst == AsyncRpmPoll::Timeout) {
                aux_rpm_valid = false;
                if (ec_.unresponsive()) {
                    latch_ec_unresponsive();
                    break;
                }
            }
            if (rst != AsyncRpmPoll::Pending) {
                const auto started = async_rpm->start_read_rpms();
                if (started == AsyncRpmStart::Unavailable && ec_.unresponsive()) {
                    latch_ec_unresponsive();
                    break;
                }
            }
            const auto now_t = std::chrono::steady_clock::now();
            if (aux_rpm_valid && aux_rpm_at.time_since_epoch().count() != 0 &&
                now_t - aux_rpm_at <= kAuxCacheMaxAge) {
                rpm1 = aux_rpm1;
                rpm2 = aux_rpm2;
            }
        } else if (want_rpm) {
            if (!ec_.read_rpms(&rpm1, &rpm2)) {
                rpm1 = -1;
                rpm2 = -1;
                if (ec_.unresponsive()) {
                    latch_ec_unresponsive();
                    break;
                }
            }
        } else if (async_rpm) {
            // Keep the one-slot channel drained when RPM display is hidden.
            int d1 = 0;
            int d2 = 0;
            (void)async_rpm->poll_read_rpms(&d1, &d2);
        }

        // ---- 4) GPU temperature / process list -----------------------------
        bool used_real_gpu = false;
        bool fresh_reading = false;
        bool timeout_now = false;
        bool gpu_conservative_full = false;
        int util = 0;
        TempReadState gpu_read_state = TempReadState::Absent;
        const GpuPresence gpu_presence = sensors_.gpu_presence();

        // Unknown is treated as "a dGPU may be present": keep metering and keep
        // fan 2 under a safety guard. Only an explicit Absent skips GPU control.
        if (gpu_presence != GpuPresence::Absent) {
            const bool force_monitoring = curves_ && curves_->force_cooling.enabled;
            if (force_monitoring && pause_until_ns_) {
                // Idle pausing freezes the last low GPU reading. That is unsafe
                // for the Force Cooling exit test if a workload starts during
                // the pause, so keep GPU metering live while the manual request
                // is enabled.
                pause_until_ns_.reset();
                log("Force Cooling enabled: resuming nvidia-smi metering");
            }
            bool pausing = pause_until_ns_.has_value() && now_ns < *pause_until_ns_;
            if (!pausing && pause_until_ns_) {
                pause_until_ns_.reset();
                log("GPU idle window over: resuming nvidia-smi polling");
            }

            if (aux) {
                // Poll a completed process query first: it may enter the idle
                // pause for this tick (so no new meter query is started).
                GpuProcList procs{};
                const auto cpst = aux->poll_gpu_clients(&procs);
                if (cpst == AuxPollStatus::Ok) {
                    const auto clients_done_at = std::chrono::steady_clock::now();
                    const bool meter_cache_fresh =
                        have_gpu_ && last_gpu_good_.time_since_epoch().count() != 0 &&
                        clients_done_at - last_gpu_good_ < kTempFreezeLimit;
                    // The query may have been in flight for a while. Only use an
                    // idle result to pause GPU polling if the latest fresh GPU
                    // reading still says cool and idle; a delayed stale result
                    // must not override a newer hot/busy reading.
                    if (!procs.unidentified && !procs.in_use && !force_monitoring &&
                        cfg_.gpu_detect.enabled && meter_cache_fresh &&
                        last_gpu_temp_ < cfg_.gpu_detect.sleep_temp && latest_gpu_util == 0) {
                        pause_until_ns_ =
                            now_ns +
                            static_cast<std::uint64_t>(std::min<std::int64_t>(cfg_.gpu_detect.delay_ms, 5000)) * 1000000ULL;
                        logf("GPU has no client processes: pausing nvidia-smi for {} s",
                             std::min<std::int64_t>(cfg_.gpu_detect.delay_ms, 5000) / 1000);
                        pausing = true;
                    }
                } else if (cpst == AuxPollStatus::Timeout) {
                    timeout_now = true;
                }

                if (pausing) {
                    // The pause exists to let the dGPU power down, and on Windows
                    // any nvidia-smi call wakes it again: there is no cheap
                    // equivalent of the Linux runtime_status read. Drain/discard
                    // any in-flight meter request so a pre-pause reading can never
                    // refresh the cache or look newer than it is; fan 2 follows the
                    // CPU-only table while paused.
                    GpuMeter discard{};
                    (void)aux->poll_gpu_meter(&discard);
                    used_real_gpu = false;
                    gpu_read_state =
                        have_gpu_ ? TempReadState::IdleKnown : TempReadState::Stale;
                } else {
                    GpuMeter m{};
                    const auto pst = aux->poll_gpu_meter(&m);
                    bool meter_ok = false;
                    bool meter_failed = false;
                    bool meter_timeout = false;
                    bool meter_no_completion = true;
                    if (pst == AuxPollStatus::Ok) {
                        meter_ok = true;
                        meter_no_completion = false;
                        gpu_timed_out_recovering = false;
                    } else if (pst == AuxPollStatus::Failed) {
                        meter_failed = true;
                        meter_no_completion = false;
                        gpu_timed_out_recovering = false;
                    } else if (pst == AuxPollStatus::Timeout) {
                        meter_timeout = true;
                        meter_no_completion = false;
                        gpu_timed_out_recovering = true;
                    } else if (pst == AuxPollStatus::Pending) {
                        meter_no_completion = false; // in flight; do not overlap
                    }

                    // One request per channel at a time; start the next request
                    // after a completion or when idle. After a timeout the
                    // wrapper's start retries recovery only once the stuck
                    // native call has actually returned.
                    if (pst != AuxPollStatus::Pending && pst != AuxPollStatus::Timeout) {
                        const auto started = aux->start_gpu_meter();
                        if (started == AuxStartStatus::Unavailable) {
                            if (gpu_timed_out_recovering) {
                                // Still waiting for the timed-out call to return:
                                // one timeout was already counted for this attempt.
                                timeout_now = true;
                            } else if (meter_no_completion) {
                                meter_timeout = true;
                                meter_no_completion = false;
                            }
                            gpu_timed_out_recovering = true;
                        }
                    }

                    const auto gpu_read_at = std::chrono::steady_clock::now();
                    if (meter_ok) {
                        last_gpu_temp_ = m.temp_c;
                        last_gpu_power_ = m.power_w;
                        have_gpu_ = true;
                        fresh_reading = true;
                        latest_gpu_util = m.util_valid ? m.util_pct : 100;
                        util = latest_gpu_util;
                        gpu_read_state = TempReadState::Fresh;
                        last_gpu_good_ = gpu_read_at;
                        consecutive_gpu_temp_failures_ = 0;
                    } else if (meter_timeout) {
                        timeout_now = true;
                        ++consecutive_gpu_temp_failures_;
                        gpu_read_state = TempReadState::Stale;
                    } else if (meter_failed) {
                        debug("nvidia-smi query failed; keeping last reading");
                        ++consecutive_gpu_temp_failures_;
                        if (have_gpu_ && last_gpu_good_.time_since_epoch().count() != 0 &&
                            gpu_read_at - last_gpu_good_ >= kTempFreezeLimit)
                            consecutive_gpu_temp_failures_ = kGpuTempFailureLimit;
                        gpu_read_state = TempReadState::Stale;
                    } else {
                        // Request still in flight (or waiting to recover): keep
                        // the cache only while it is fresh.
                        gpu_read_state = TempReadState::Stale;
                    }

                    const bool cache_expired =
                        have_gpu_ && last_gpu_good_.time_since_epoch().count() != 0 &&
                        gpu_read_at - last_gpu_good_ >= kTempFreezeLimit;
                    if (meter_ok) {
                        used_real_gpu = true;
                    } else if (have_gpu_ && !cache_expired) {
                        used_real_gpu = true;
                    } else {
                        // Never steer fan 2 on an expired cached GPU reading:
                        // fall into the conservative 100% guard until fresh data
                        // arrives. An auxiliary read delay must not halt CPU
                        // temperature sampling/fan control.
                        used_real_gpu = false;
                        gpu_read_state = TempReadState::Stale;
                    }
                    util = latest_gpu_util;

                    // A hot or busy GPU cannot be about to idle, so the process
                    // query is only started after a fresh meter reading.
                    const bool clients_due =
                        !last_gpu_clients_check_ns_ ||
                        now_ns - *last_gpu_clients_check_ns_ >= kGpuClientsCheckIntervalNs;
                    if (meter_ok && used_real_gpu && fresh_reading && !force_monitoring &&
                        cfg_.gpu_detect.enabled &&
                        last_gpu_temp_ < cfg_.gpu_detect.sleep_temp && util == 0 &&
                        clients_due) {
                        last_gpu_clients_check_ns_ = now_ns;
                        const auto cstarted =
                            aux->start_gpu_clients(cfg_.gpu_detect.proc_exclude);
                        if (cstarted == AuxStartStatus::Unavailable) {
                            timeout_now = true;
                        }
                    }
                }
                // Only an explicit Absent (the branch below) or the intentional
                // idle pause (IdleKnown) may put fan 2 on the CPU-only curve. A
                // Present/Unknown GPU without a usable temperature reading (no
                // fresh reading / expired cache) gets the conservative 100% guard.
                gpu_conservative_full =
                    !used_real_gpu && gpu_read_state != TempReadState::IdleKnown;
            } else {
                // Synchronous fallback for lightweight fake/sim backends.
                if (pausing) {
                    used_real_gpu = false;
                    gpu_read_state =
                        have_gpu_ ? TempReadState::IdleKnown : TempReadState::Stale;
                } else {
                    GpuMeter m{};
                    const auto st = sensors_.gpu_meter(&m);
                    const auto gpu_read_at = std::chrono::steady_clock::now();
                    if (st == QueryStatus::Ok) {
                        last_gpu_temp_ = m.temp_c;
                        last_gpu_power_ = m.power_w;
                        have_gpu_ = true;
                        fresh_reading = true;
                        util = m.util_valid ? m.util_pct : 100;
                        gpu_read_state = TempReadState::Fresh;
                        last_gpu_good_ = gpu_read_at;
                        consecutive_gpu_temp_failures_ = 0;
                    } else {
                        if (st == QueryStatus::Timeout) {
                            timeout_now = true;
                        } else {
                            debug("nvidia-smi query failed; keeping last reading");
                        }
                        ++consecutive_gpu_temp_failures_;
                        if (have_gpu_ && last_gpu_good_.time_since_epoch().count() != 0 &&
                            gpu_read_at - last_gpu_good_ >= kTempFreezeLimit)
                            consecutive_gpu_temp_failures_ = kGpuTempFailureLimit;
                        gpu_read_state = TempReadState::Stale;
                    }
                    used_real_gpu = have_gpu_;

                    const bool clients_due =
                        !last_gpu_clients_check_ns_ ||
                        now_ns - *last_gpu_clients_check_ns_ >= kGpuClientsCheckIntervalNs;
                    if (used_real_gpu && fresh_reading && !force_monitoring &&
                        cfg_.gpu_detect.enabled &&
                        last_gpu_temp_ < cfg_.gpu_detect.sleep_temp && util == 0 &&
                        clients_due) {
                        last_gpu_clients_check_ns_ = now_ns;
                        GpuProcList procs{};
                        const auto pst =
                            sensors_.gpu_clients(cfg_.gpu_detect.proc_exclude, &procs);
                        if (pst == QueryStatus::Timeout) {
                            timeout_now = true;
                        } else if (pst == QueryStatus::Ok && !procs.unidentified &&
                                   !procs.in_use) {
                            pause_until_ns_ =
                                now_ns +
                                static_cast<std::uint64_t>(std::min<std::int64_t>(cfg_.gpu_detect.delay_ms, 5000)) *
                                    1000000ULL;
                            logf("GPU has no client processes: pausing nvidia-smi for {} s",
                                 std::min<std::int64_t>(cfg_.gpu_detect.delay_ms, 5000) / 1000);
                            used_real_gpu = false;
                            gpu_read_state = TempReadState::IdleKnown;
                        }
                    }
                }
                gpu_conservative_full =
                    !used_real_gpu && gpu_read_state != TempReadState::IdleKnown;
            }
        } else {
            consecutive_gpu_temp_failures_ = 0;
        }
        if (sensors_.unresponsive()) {
            latch_sensor_unresponsive();
            break;
        }

        if (used_real_gpu && fresh_reading)
            gpu_hist_.push(last_gpu_power_);
        else if (!used_real_gpu)
            gpu_hist_.clear();

        if (!logged_gpu_mode_ || used_real_gpu != prev_gpu_active_) {
            log(used_real_gpu
                    ? "GPU fan mode: GPU+CPU (dGPU active)"
                    : gpu_conservative_full
                          ? "GPU fan mode: no usable GPU temperature yet (fan 2 forced to 100%)"
                          : "GPU fan mode: CPU-only (dGPU idle/absent)");
            logged_gpu_mode_ = true;
            prev_gpu_active_ = used_real_gpu;
        }
        if (gpu_conservative_full != prev_gpu_guard_) {
            if (gpu_conservative_full)
                errorf("GPU is {} with no usable temperature reading; forcing fan 2 to 100% "
                       "(conservative GPU guard) until a reading succeeds or repeated failures "
                       "return both fans to EC auto",
                       gpu_presence == GpuPresence::Present ? "present" : "not confirmed absent");
            else if (prev_gpu_guard_)
                log("conservative GPU guard released");
            prev_gpu_guard_ = gpu_conservative_full;
        }

        if (timeout_now != prev_timeout_) {
            if (timeout_now)
                errorf("nvidia-smi exceeded the {} s timeout (meter or process query); "
                       "using last good GPU data where needed",
                       kNvidiaSmiTimeoutMs / 1000);
            else
                log("nvidia-smi responding again");
            prev_timeout_ = timeout_now;
        }
        if (consecutive_gpu_temp_failures_ >= kGpuTempFailureLimit) {
            halt_for_sensor_fault(false, "GPU temperature", consecutive_gpu_temp_failures_);
            break;
        }

        // The policy sees unassisted/unforced targets reported by the fan
        // threads. Reading base_target here is intentional: assist must not feed
        // on its own PWM boost and keep itself latched forever.
        int cpu_base_target = 0;
        int gpu_base_target = 0;
        {
            std::lock_guard lock(mu_);
            cpu_base_target = snap_.fans[0].base_target;
            gpu_base_target = snap_.fans[1].base_target;
        }
        FanPolicyInput policy_in;
        policy_in.cpu_state = cpu_temp_fresh ? TempReadState::Fresh : TempReadState::Stale;
        policy_in.gpu_state = gpu_read_state;
        policy_in.cpu_temp = cpu_temp_now;
        policy_in.gpu_temp = last_gpu_temp_;
        policy_in.cpu_base_target = cpu_base_target;
        policy_in.gpu_base_target = gpu_base_target;
        const PolicyOutput policy_out =
            fan_policy_.evaluate(curves_->fan_assist, curves_->force_cooling, policy_in, now_ns);

        Snapshot next;
        next.gpu_mode = used_real_gpu;
        next.gpu_presence = gpu_presence;
        next.policy = policy_out;

        next.fans[0].temp = cpu_temp_now;
        next.fans[0].avg_power = cpu_hist_.average_tail(kPowerDisplaySamples);
        next.fans[0].params = &cfg_.cpu;
        next.fans[0].rpm = rpm1;

        if (used_real_gpu) {
            next.fans[1].temp = last_gpu_temp_;
            next.fans[1].avg_power = gpu_hist_.average_tail(kPowerDisplaySamples);
            next.fans[1].params = &cfg_.gpu;
        } else if (gpu_conservative_full) {
            // Conservative guard for a Present/Unknown GPU without a usable
            // temperature reading: the actual temperature is unknown (UI shows
            // "--"); the fan thread ignores temp/curve/max_speed and targets
            // 100% whenever conservative_full is set.
            next.fans[1].temp = 0;
            next.fans[1].avg_power = 0.0;
            next.fans[1].params = &cfg_.gpu;
            next.fans[1].conservative_full = true;
        } else {
            // CPU-only mode: fan 2 borrows CPU temperature/power and the CPU
            // curve, with [gpu_cpu_only] supplying only its speed ceiling.
            next.fans[1].temp = cpu_temp_now;
            next.fans[1].avg_power = cpu_hist_.average_tail(kPowerDisplaySamples);
            next.fans[1].params = &cfg_.gpu_cpu_only;
        }
        next.fans[1].rpm = rpm2;

        // Hand each fan the table that applies to it. Fan 2 follows
        // the GPU curve while the dGPU drives it, the GPU curve at the forced
        // 100% guard target while the GPU has no usable temperature reading,
        // and the CPU curve only in CPU-only mode (explicit Absent or the
        // intentional idle pause).
        next.fans[0].curve = &curves_->cpu;
        next.fans[0].curve_target = curves_->cpu.speed_at(cpu_temp_now);
        next.fans[1].curve =
            (used_real_gpu || gpu_conservative_full) ? &curves_->gpu : &curves_->cpu;
        next.fans[1].curve_target =
            gpu_conservative_full ? 100 : next.fans[1].curve->speed_at(next.fans[1].temp);

        {
            std::lock_guard lock(mu_);
            if (ec_fault_.load(std::memory_order_acquire)) {
                // A fan thread detected the EC timeout while this sample was in
                // progress. Never overwrite its unresponsive latch with a new
                // ordinary snapshot.
                snap_.ec_unresponsive = true;
                snap_.policy = {};
            } else if (sensor_fault_.load(std::memory_order_acquire)) {
                snap_.sensor_unresponsive = true;
                snap_.policy = {};
            } else {
                // The fan threads own speed; keep what they last wrote.
                next.fans[0].speed = snap_.fans[0].speed;
                next.fans[1].speed = snap_.fans[1].speed;
                next.fans[0].base_target = snap_.fans[0].base_target;
                next.fans[1].base_target = snap_.fans[1].base_target;
                next.fans[0].write_error = snap_.fans[0].write_error;
                next.fans[1].write_error = snap_.fans[1].write_error;
                snap_ = next;
            }
            ++snapshot_seq_;
        }
        data_cv_.notify_all();
        if (ec_fault_.load(std::memory_order_acquire) ||
            sensor_fault_.load(std::memory_order_acquire))
            break;
    }
}

void Control::fan_loop(std::stop_token stop, int fan) {
    struct ExitCounter {
        std::atomic<int>& count;
        ~ExitCounter() { count.fetch_add(1, std::memory_order_release); }
    } exit_counter{fan_exits_};
    const int index = fan - 1;
    int cur_speed = 0;
    bool seeded_takeover = false;
    std::uint64_t seen_seq = 0;
    {
        std::lock_guard lock(mu_);
        const int max_speed = snap_.fans[index].params->max_speed;
        seeded_takeover = seeded_;
        cur_speed = seeded_ ? std::clamp(snap_.fans[index].speed, 0, max_speed) : 0;
        // Wait for an actual sample from this start, not a cached snapshot
        // from before a hot update. If the sampler has already published,
        // its sequence differs from the captured starting generation.
        seen_seq = start_snapshot_seq_;
    }

    // No EC write happens before the sampler publishes the first complete
    // snapshot (CPU + GPU startup data ready). On a cold start the first write
    // goes straight to the computed curve target; on a seeded start/restart the
    // previous duty is re-asserted first so pause/resume and reload keep their
    // existing slew/continuity behavior.
    bool takeover_pending = true;
    auto last_tick = std::chrono::steady_clock::now();
    // Set after a failed EC write: retrying immediately would collide with the
    // ACPI EC driver while it is resetting the controller.
    auto write_pause_until = std::chrono::steady_clock::time_point{};
    // Fractional-percent remainder for slew limiting, kept across ticks so low
    // rates are exact; refunded when a step is computed but not written.
    SlewState slew;
    bool conservative_active = false;
    // Set only when the next control step needs a timer (a curve ramp or a
    // pending retry). A fan that has reached its target
    // is idle here and waits exclusively for the next temperature snapshot.
    std::optional<std::chrono::milliseconds> periodic_wait;

    while (!stop.stop_requested() &&
           !halt_requested()) {
        FanInput in;
        PolicyOutput policy;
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
            if (halt_requested())
                break;
            woken_by_sample = snapshot_seq_ != seen_seq;
            seen_seq = snapshot_seq_;
            in = snap_.fans[index];
            policy = snap_.policy;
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

        const int max_speed = in.params->max_speed;
        int base_target = cur_speed;
        bool curve_safety = false;
        if (in.conservative_full != conservative_active) {
            // Entering/leaving the unknown-GPU guard starts fresh hysteresis so
            // a target computed before the guard cannot linger after it ends.
            conservative_active = in.conservative_full;
            curve_safety_active_[index] = false;
            have_curve_temp_[index] = false;
            have_curve_target_[index] = false;
            curve_up_pending_[index] = false;
        }
        if (in.conservative_full) {
            base_target = 100;
        } else if (in.curve == nullptr) {
            // The sampler always publishes a curve. Keep the last duty if an
            // incomplete snapshot ever arrives during shutdown.
            base_target = cur_speed;
        } else {
            if (curve_src_[index] != in.curve) {
                // Fan 2 switches between the GPU and CPU curves when the dGPU
                // goes idle/active. A target computed from the other curve is
                // meaningless here: start with a fresh hysteresis state so the
                // new curve applies immediately.
                curve_src_[index] = in.curve;
                curve_safety_active_[index] = false;
                have_curve_temp_[index] = false;
                have_curve_target_[index] = false;
                curve_up_pending_[index] = false;
            }
            // The temperature selects the duty directly. The slew rate is
            // time-based (%/s); safety_temp jumps to 100% without any limiting
            // and bypasses max_speed (max_speed only caps ordinary curve
            // targets and Fan Assist, never emergency cooling).
            const int hysteresis = curves_->transition_c;
            curve_safety = in.temp >= in.curve->safety_temp;
            const bool safety_changed = curve_safety != curve_safety_active_[index];
            curve_safety_active_[index] = curve_safety;

            const auto apply_curve_target = [&](int temp, int target) {
                base_target = target;
                last_curve_temp_[index] = temp;
                have_curve_temp_[index] = true;
                curve_target_[index] = target;
                have_curve_target_[index] = true;
                curve_up_pending_[index] = false;
            };

            if (!have_curve_temp_[index] || safety_changed) {
                apply_curve_target(in.temp, curve_safety ? 100 : in.curve->speed_at(in.temp));
            } else if (curve_safety) {
                apply_curve_target(in.temp, 100);
            } else {
                const bool falling =
                    hysteresis == 0 ? in.temp < last_curve_temp_[index]
                                    : last_curve_temp_[index] - in.temp >= hysteresis;
                const bool rising =
                    hysteresis == 0 ? in.temp > last_curve_temp_[index]
                                    : in.temp - last_curve_temp_[index] >= hysteresis;
                if (falling) {
                    // Cooling is never delayed: only upward moves can be a short
                    // spike, and waiting to spin down would just prolong noise.
                    apply_curve_target(in.temp, in.curve->speed_at(in.temp));
                } else if (rising && curves_->up_confirm_sec > 0) {
                    if (!curve_up_pending_[index]) {
                        curve_up_pending_[index] = true;
                        curve_up_since_[index] = now;
                        debugf("fan {}: temp rise to {} C pending confirmation ({} s)",
                               fan, in.temp, curves_->up_confirm_sec);
                    }
                    if (now - curve_up_since_[index] >=
                        std::chrono::seconds(curves_->up_confirm_sec)) {
                        apply_curve_target(in.temp, in.curve->speed_at(in.temp));
                    } else if (have_curve_target_[index]) {
                        // Keep pushing toward the last confirmed target; a
                        // window-open style spike should not start a ramp.
                        base_target = curve_target_[index];
                    }
                } else if (rising) {
                    apply_curve_target(in.temp, in.curve->speed_at(in.temp));
                } else {
                    if (curve_up_pending_[index])
                        debugf("fan {}: short temperature rise ignored (temp {} C)", fan,
                               in.temp);
                    curve_up_pending_[index] = false;
                    if (have_curve_target_[index])
                        base_target = curve_target_[index];
                }
            }
            if (curve_safety)
                base_target = 100; // emergency cooling is not capped by max_speed
            else
                base_target = std::clamp(base_target, 0, max_speed);
        }

        // Unified policy layer: Fan Assist can only raise the curve target;
        // Force Cooling overrides both fans to legal 100% and bypasses slew.
        int final_desired = base_target;
        int target = base_target;
        bool slew_limited = false;
        if (policy.force_cooling || curve_safety || in.conservative_full) {
            // Both emergency paths and the unknown-GPU guard target legal 100%:
            // they bypass max_speed, Fan Assist and slew limiting so a low
            // ceiling can never prevent safety cooling of an unverified GPU.
            final_desired = 100;
            target = 100;
            slew.reset();
        } else {
            final_desired =
                std::clamp(base_target + policy.assist_add[index], 0, max_speed);
            target = final_desired;
            if (!curve_safety && curves_->rate_limit) {
                slew_limited = true;
                target = slew_step(cur_speed, target, curves_->up_rate, curves_->down_rate, dt,
                                   slew);
            } else {
                slew.reset();
            }
        }

        const bool initial_takeover = takeover_pending;
        if (initial_takeover) {
            if (seeded_takeover && !policy.force_cooling && !curve_safety &&
                !in.conservative_full) {
                // Preserve prior duty only for normal continuity, never before
                // a newly observed emergency/unknown GPU condition.
                target = cur_speed;
            } else {
                // Cold start: the first EC write is the already-computed target
                // from the complete temperature snapshot. No 20% placeholder and
                // no slew ramp before the real curve applies.
                target = final_desired;
            }
            slew.reset();
            slew_limited = false;
        }

        if (in.curve != nullptr && target != cur_speed)
            debugf("fan {}: {} -> {} curve-driven (temp {}, safety {}, dt {:.2f}s, assist +{}, "
                   "force {})",
                   fan, cur_speed, target, in.temp, in.curve->safety_temp, dt,
                   policy.assist_add[index], policy.force_cooling);

        const bool need_write = takeover_pending || target != cur_speed;
        bool immediate_followup = false;
        if (need_write && now >= write_pause_until) {
            // Only advance the applied speed after the EC accepted the write.
            // If ACPI is resetting the EC, hammering it with retries makes the
            // outage longer; back off for a second and try the same target again.
            if (ec_.set_speed(fan, target) == 0) {
                cur_speed = target;
                if (takeover_pending) {
                    takeover_pending = false;
                    immediate_followup =
                        seeded_takeover && initial_takeover && final_desired != cur_speed;
                }
                slew.commit();
                std::lock_guard lock(mu_);
                snap_.fans[index].write_error = false;
            } else {
                if (slew_limited)
                    slew.refund(); // the deducted percent was not applied
                write_pause_until = std::chrono::steady_clock::now() + std::chrono::seconds(1);
                {
                    std::lock_guard lock(mu_);
                    snap_.fans[index].write_error = true;
                }
                if (ec_.unresponsive()) {
                    latch_ec_unresponsive();
                    return;
                }
                errorf("fan {}: EC write failed, backing off 1 s (temp {})", fan, in.temp);
            }
        } else {
            if (target != cur_speed && slew_limited)
                slew.refund(); // computed while backing off; not sent to the EC
            if (!takeover_pending && target == cur_speed) {
                // A previous target write may have failed, but the current desired
                // speed is the duty that is already applied. No retry is pending and
                // the controller is healthy again.
                std::lock_guard lock(mu_);
                snap_.fans[index].write_error = false;
            }
        }

        {
            std::lock_guard lock(mu_);
            snap_.fans[index].speed = cur_speed;
            snap_.fans[index].base_target = base_target;
        }

        if (immediate_followup) {
            periodic_wait = std::chrono::milliseconds(1);
        } else if (!takeover_pending && final_desired == cur_speed) {
            periodic_wait.reset();
        } else if (now < write_pause_until) {
            periodic_wait = std::max(
                std::chrono::ceil<std::chrono::milliseconds>(write_pause_until - now),
                std::chrono::milliseconds(1));
        } else {
            // Continue a slew-limited ramp at tick_ms without needing a new
            // temperature sample; a new sample still wakes the wait early.
            periodic_wait = std::max(std::chrono::milliseconds(curves_->tick_ms),
                                     std::chrono::milliseconds(1));
        }
    }
}

} // namespace cfc
