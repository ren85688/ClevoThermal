// Integration tests for Control's scheduling, RPM gating and GPU process-query
// throttle. No hardware or driver is touched: the backends are small fakes.
#include "control.hpp"
#include "display_sensors.hpp"
#include "ec_timeout.hpp"
#include "engine.hpp"
#include "log.hpp"
#include "sensors_timeout.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <filesystem>
#include <mutex>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

// Link-time fakes for the display worker test. display_sensors.cpp only calls
// these three functions; no real PawnIO, disk or power-plan code is linked into
// this test executable.
namespace cfc::pch {
std::atomic<int> g_fake_pch_reads{0};
bool read(int* celsius, std::string* why, unsigned) {
    ++g_fake_pch_reads;
    if (celsius)
        *celsius = 77;
    if (why)
        why->clear();
    return true;
}
void shutdown() {}
} // namespace cfc::pch

namespace cfc::disk {
std::atomic<int> g_fake_disk_reads{0};
bool read_all(std::vector<DiskTemp>* out, std::string* why, unsigned) {
    ++g_fake_disk_reads;
    if (out)
        out->assign(1, DiskTemp{0, 48, L"Fake NVMe"});
    if (why)
        why->clear();
    return true;
}
bool unresponsive() { return false; }
} // namespace cfc::disk

namespace cfc::power {
std::atomic<int> g_fake_pcie_reads{0};
bool pcie_saving_active() {
    ++g_fake_pcie_reads;
    return true;
}
} // namespace cfc::power

namespace {

using namespace std::chrono_literals;
using Clock = std::chrono::steady_clock;

int g_failures = 0;

void check(bool ok, const char* what) {
    std::printf("%s %s\n", ok ? "[ ok ]" : "[FAIL]", what);
    if (!ok)
        g_failures++;
}

template <class Pred>
bool wait_until(Pred&& pred, std::chrono::milliseconds timeout) {
    const auto deadline = Clock::now() + timeout;
    for (;;) {
        if (pred())
            return true;
        if (Clock::now() >= deadline)
            return false;
        std::this_thread::sleep_for(5ms);
    }
}

class FakeEc final : public cfc::IEc {
public:
    bool init(std::string*) override { return true; }

    int set_speed(int fan, int percent) override {
        if (fan != 1 && fan != 2)
            return -1;
        if (fail_writes.load())
            return -1;
        std::lock_guard lock(mu_);
        auto_[fan - 1] = false;
        speed_[fan - 1] = percent;
        history_[fan - 1].push_back(percent);
        ++set_calls_[fan - 1];
        cv_.notify_all();
        return 0;
    }

    int set_auto(int fan) override {
        if (fan != 1 && fan != 2)
            return -1;
        ++auto_calls_[fan - 1];
        if (auto_fail_remaining[fan - 1].load() > 0) {
            auto_fail_remaining[fan - 1].fetch_sub(1);
            return -1;
        }
        std::lock_guard lock(mu_);
        auto_[fan - 1] = true;
        return 0;
    }

    bool is_auto(int fan) const {
        std::lock_guard lock(mu_);
        return auto_[fan - 1];
    }
    int auto_calls(int fan) const { return auto_calls_[fan - 1].load(); }

    bool read_rpms(int* fan1_rpm, int* fan2_rpm) override {
        if (!fan1_rpm || !fan2_rpm)
            return false;
        ++rpm_batches;
        *fan1_rpm = 1111;
        *fan2_rpm = 2222;
        return true;
    }

    const char* backend() const override { return "fake"; }

    bool wait_for_speed(int fan, int percent, std::chrono::milliseconds timeout) {
        std::unique_lock lock(mu_);
        return cv_.wait_for(lock, timeout, [&] { return speed_[fan - 1] == percent; });
    }

    int speed(int fan) const {
        std::lock_guard lock(mu_);
        return speed_[fan - 1];
    }

    std::vector<int> history(int fan) const {
        std::lock_guard lock(mu_);
        return history_[fan - 1];
    }

    std::atomic<int> rpm_batches{0};
    std::atomic<bool> fail_writes{false};
    std::array<std::atomic<int>, 2> auto_fail_remaining{0, 0};
    std::array<std::atomic<int>, 2> auto_calls_{0, 0};

private:
    mutable std::mutex mu_;
    std::condition_variable cv_;
    int speed_[2] = {20, 20};
    int set_calls_[2] = {0, 0};
    bool auto_[2] = {true, true};
    std::vector<int> history_[2];
};

class BlockingEc final : public cfc::IEc {
public:
    struct Shared {
        std::atomic<bool> entered{false};
        std::atomic<bool> release{false};
        std::atomic<bool> block_enabled{true};
        std::atomic<int> auto_calls{0};
        std::mutex mu;
        std::condition_variable cv;
    };

    explicit BlockingEc(std::shared_ptr<Shared> shared) : shared_(std::move(shared)) {}

    bool init(std::string*) override { return true; }

    int set_speed(int, int) override {
        shared_->entered.store(true);
        std::unique_lock lock(shared_->mu);
        shared_->cv.wait(lock, [&] { return shared_->release.load(); });
        return 0;
    }

    int set_auto(int) override {
        ++shared_->auto_calls;
        return 0;
    }

    bool read_rpms(int* fan1_rpm, int* fan2_rpm) override {
        if (!fan1_rpm || !fan2_rpm)
            return false;
        *fan1_rpm = 1111;
        *fan2_rpm = 2222;
        return true;
    }

    const char* backend() const override { return "blocking-test"; }

private:
    std::shared_ptr<Shared> shared_;
};

class BlockingSensors final : public cfc::ISensors {
public:
    explicit BlockingSensors(std::shared_ptr<BlockingEc::Shared> shared)
        : shared_(std::move(shared)) {}
    bool open(std::string*) override { return true; }
    std::optional<int> cpu_temp_c() override {
        if (!shared_->block_enabled.load())
            return 50;
        shared_->entered.store(true);
        std::unique_lock lock(shared_->mu);
        shared_->cv.wait(lock, [&] { return shared_->release.load(); });
        return 50;
    }
    std::optional<std::uint64_t> cpu_energy_uj() override { return std::nullopt; }
    bool gpu_present() const override { return false; }
    cfc::QueryStatus gpu_meter(cfc::GpuMeter* out) override {
        *out = {};
        return cfc::QueryStatus::Failed;
    }
    cfc::QueryStatus gpu_clients(const std::vector<std::string>&,
                                 cfc::GpuProcList*) override {
        return cfc::QueryStatus::Failed;
    }
    std::string temp_source_name() const override { return "blocking-sensor"; }

private:
    std::shared_ptr<BlockingEc::Shared> shared_;
};

// Non-blocking sensors whose GPU answers are configurable, used to check that
// the bounded wrapper forwards successful readings instead of timing them out.
class OkSensors final : public cfc::ISensors {
public:
    bool open(std::string* err) override {
        if (fail_open) {
            if (err)
                *err = "ok-sensors open refused";
            return false;
        }
        return true;
    }
    std::optional<int> cpu_temp_c() override { return 52; }
    std::optional<std::uint64_t> cpu_energy_uj() override { return 123456; }
    bool gpu_present() const override { return true; }
    cfc::QueryStatus gpu_meter(cfc::GpuMeter* out) override {
        if (fail_gpu)
            return cfc::QueryStatus::Failed;
        out->temp_c = 63;
        out->power_w = 41.5;
        out->util_pct = 35;
        out->util_valid = util_valid;
        return cfc::QueryStatus::Ok;
    }
    cfc::QueryStatus gpu_clients(const std::vector<std::string>&,
                                 cfc::GpuProcList* out) override {
        if (fail_gpu)
            return cfc::QueryStatus::Failed;
        out->names = {"render.exe", "compute.exe"};
        out->unidentified = false;
        out->in_use = true;
        return cfc::QueryStatus::Ok;
    }
    std::string temp_source_name() const override { return "ok-sensor"; }

    bool fail_open = false;
    bool fail_gpu = false;
    bool util_valid = true;
};

class FakeSensors final : public cfc::ISensors {
public:
    bool open(std::string*) override { return true; }

    std::optional<int> cpu_temp_c() override {
        ++cpu_reads;
        if (cpu_temp_fail.load())
            return std::nullopt;
        return cpu_temp.load();
    }

    std::optional<std::uint64_t> cpu_energy_uj() override {
        if (!energy_available.load() || energy_fail.load())
            return std::nullopt;
        const auto step = energy_step_uj.load();
        return energy.fetch_add(step) + step;
    }

    bool gpu_present() const override { return gpu_is_present.load(); }

    cfc::QueryStatus gpu_meter(cfc::GpuMeter* out) override {
        ++gpu_meter_calls;
        if (gpu_meter_timeout.load())
            return cfc::QueryStatus::Timeout;
        out->temp_c = gpu_temp.load();
        out->power_w = gpu_power.load();
        out->util_pct = gpu_util.load();
        out->util_valid = gpu_util_valid.load();
        return cfc::QueryStatus::Ok;
    }

    cfc::QueryStatus gpu_clients(const std::vector<std::string>&,
                                 cfc::GpuProcList* out) override {
        ++gpu_client_reads;
        out->names.clear();
        out->unidentified = false;
        // Keep the GPU active so this test observes query throttling, not the
        // idle-pause state transition that follows an empty process list.
        out->in_use = gpu_clients_in_use.load();
        return cfc::QueryStatus::Ok;
    }

    std::atomic<int> cpu_temp{50};
    std::atomic<bool> cpu_temp_fail{false};
    std::atomic<bool> gpu_is_present{false};
    std::atomic<int> gpu_temp{50};
    std::atomic<int> gpu_util{0};
    std::atomic<bool> gpu_util_valid{true};
    std::atomic<bool> gpu_clients_in_use{true};
    std::atomic<int> cpu_reads{0};
    std::atomic<int> gpu_client_reads{0};
    std::atomic<int> gpu_meter_calls{0};
    std::atomic<bool> gpu_meter_timeout{false};
    std::atomic<double> gpu_power{20.0};
    std::atomic<bool> energy_available{true};
    std::atomic<bool> energy_fail{false};
    std::atomic<std::uint64_t> energy_step_uj{2'000'000ULL};
    std::atomic<std::uint64_t> energy{0};
};

cfc::Config make_config(int detect_interval_ms) {
    (void)detect_interval_ms; // retained in test call sites; sampling now comes from curve.toml
    cfc::Config cfg;
    cfg.cpu.max_speed = 100;
    cfg.gpu = cfg.cpu;
    cfg.gpu_cpu_only = cfg.cpu;
    return cfg;
}

void test_sampler_stop_is_prompt() {
    const auto cfg = make_config(2000);
    auto curves = cfc::default_curves();
    curves.interval_sec = 10;
    curves.show_rpm = false;
    curves.show_power = false;

    FakeEc ec;
    FakeSensors sensors;
    cfc::Control control(cfg, ec, sensors, &curves);
    std::string err;
    check(control.probe(&err), "control probe succeeds with fake sensors");
    control.start();
    std::this_thread::sleep_for(150ms);
    const auto started = Clock::now();
    control.stop();
    const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - started);
    check(elapsed < 1000ms, "stop interrupts a 10 s sampler wait promptly");
}

void test_rpm_reads_follow_display_setting() {
    // Curve mode, RPM hidden: no tachometer read at all.
    {
        const auto cfg = make_config(2000);
        auto curves = cfc::default_curves();
        curves.interval_sec = 1;
        curves.show_rpm = false;
        curves.show_power = false;
        FakeEc ec;
        FakeSensors sensors;
        cfc::Control control(cfg, ec, sensors, &curves);
        std::string err;
        check(control.probe(&err), "probe for curve-mode RPM-hidden case");
        control.start();
        const bool sampled =
            wait_until([&] { return control.snapshot().fans[0].temp == 50; }, 2000ms);
        check(sampled && ec.rpm_batches.load() == 0,
              "curve mode with RPM hidden performs no RPM transactions");
        control.stop();
    }

    // Curve mode, RPM shown: both fans come from one batch read per sample.
    {
        const auto cfg = make_config(2000);
        auto curves = cfc::default_curves();
        curves.interval_sec = 1;
        curves.show_rpm = true;
        curves.show_power = false;
        FakeEc ec;
        FakeSensors sensors;
        cfc::Control control(cfg, ec, sensors, &curves);
        std::string err;
        check(control.probe(&err), "probe for curve-mode RPM-shown case");
        control.start();
        const bool sampled = wait_until(
            [&] {
                const auto snap = control.snapshot();
                return snap.fans[0].rpm == 1111 && snap.fans[1].rpm == 2222;
            },
            2000ms);
        check(sampled && ec.rpm_batches.load() == 1,
              "both displayed fan speeds come from one RPM batch per sample");
        control.stop();
    }

}

void test_gpu_process_queries_are_throttled() {
    auto cfg = make_config(100);
    cfg.gpu_detect.enabled = true;
    cfg.gpu_detect.delay_ms = 30000;
    cfg.gpu_detect.sleep_temp = 60;
    auto curves = cfc::default_curves();
    curves.interval_sec = 1;
    curves.show_rpm = false;
    curves.show_power = false;

    FakeEc ec;
    FakeSensors sensors;
    sensors.gpu_is_present = true;
    cfc::Control control(cfg, ec, sensors, &curves);
    std::string err;
    check(control.probe(&err), "probe for GPU process throttle case");
    control.start();
    const bool queried = wait_until([&] { return sensors.gpu_client_reads.load() >= 1; }, 2000ms);
    std::this_thread::sleep_for(1500ms);
    check(queried && sensors.gpu_client_reads.load() == 1,
          "idle-GPU process list is queried once instead of every pre-5-s sample");
    check(control.snapshot().gpu_mode, "GPU meter path remains active while clients are in use");
    control.stop();
}

void test_curve_ramp_continues_until_target() {
    const auto cfg = make_config(200);
    auto curves = cfc::default_curves();
    curves.interval_sec = 3;
    curves.transition_c = 0;
    curves.rate_limit = true;
    curves.up_rate = 100;
    curves.down_rate = 100;
    curves.tick_ms = 50;
    curves.show_rpm = false;
    curves.show_power = false;
    curves.cpu.points = {{0, 80}, {100, 80}};
    curves.gpu.points = curves.cpu.points;

    FakeEc ec;
    FakeSensors sensors;
    cfc::Control control(cfg, ec, sensors, &curves);
    std::string err;
    check(control.probe(&err), "probe for timed curve-ramp case");
    const int reads_after_probe = sensors.cpu_reads.load();
    control.start();
    const bool reached = ec.wait_for_speed(1, 80, 6500ms);
    check(reached, "timed ticks finish the curve ramp before the next sample");
    check(reached && sensors.cpu_reads.load() == reads_after_probe + 1,
          "curve ramp reaches its target without waiting for another temperature sample");
    const auto history = ec.history(1);
    check(history.size() >= 3 && history.front() == 20 && history[1] < 80,
          "first step after a stable wait is slew-limited instead of jumping to the target");
    control.stop();
}

void test_force_cooling_checks_target_before_starting() {
    const auto cfg = make_config(200);
    auto curves = cfc::default_curves();
    curves.interval_sec = 1;
    curves.show_rpm = false;
    curves.show_power = false;
    curves.force_cooling.enabled = true;
    curves.force_cooling.target_temp = 90;

    FakeEc ec;
    FakeSensors sensors;
    sensors.cpu_temp = 70; // below the manually armed target
    cfc::Control control(cfg, ec, sensors, &curves);
    std::string err;
    check(control.probe(&err), "probe for below-target Force Cooling case");
    control.start();
    const bool cancelled = wait_until(
        [&] { return control.snapshot().policy.force_cooling_finished; }, 2500ms);
    check(cancelled && !control.snapshot().policy.force_cooling,
          "manual Force Cooling checks temperature and cancels below target");
    std::this_thread::sleep_for(300ms);
    check(ec.speed(1) < 100 && ec.speed(2) < 100,
          "below-target manual Force Cooling never drives either fan to 100%");
    control.stop();
}

void test_force_cooling_overrides_rate_limit() {
    const auto cfg = make_config(200);
    auto curves = cfc::default_curves();
    curves.interval_sec = 1;
    curves.rate_limit = true;
    curves.up_rate = 1;
    curves.down_rate = 1;
    curves.tick_ms = 200;
    curves.show_rpm = false;
    curves.show_power = false;
    curves.force_cooling.enabled = true;
    curves.force_cooling.target_temp = 90;

    FakeEc ec;
    FakeSensors sensors;
    // At the target, the manual request passes its first check and overrides
    // the ordinary ramp.
    sensors.cpu_temp = 90;
    cfc::Control control(cfg, ec, sensors, &curves);
    std::string err;
    check(control.probe(&err), "probe for Force Cooling integration case");
    control.start();
    const bool cpu_full = ec.wait_for_speed(1, 100, 3000ms);
    const bool gpu_full = ec.wait_for_speed(2, 100, 1000ms);
    check(cpu_full && gpu_full,
          "manual Force Cooling drives both fans to 100% when CPU is at target");
    check(control.snapshot().policy.force_cooling,
          "Force Cooling state is published for UI status");

    sensors.cpu_temp = 70;
    const bool released = wait_until(
        [&] { return !control.snapshot().policy.force_cooling; }, 2500ms);
    // down_rate is 1 %/s with a 200 ms tick: the first whole percent is emitted
    // after ~1 s (the old integer rounding dropped 1% on every single tick).
    const bool dropping = wait_until([&] { return ec.speed(1) < 100; }, 2500ms);
    check(released && control.snapshot().policy.force_cooling_finished && dropping &&
              ec.speed(1) > 90,
          "automatic Force Cooling release returns to the normal slew-limited curve");
    control.stop();
}

void test_curve_hot_update_keeps_snapshot_and_duties() {
    const auto cfg = make_config(200);
    auto curves = cfc::default_curves();
    curves.interval_sec = 1;
    curves.rate_limit = false;
    curves.show_rpm = false;
    curves.show_power = false;
    curves.cpu.points = {{0, 60}, {100, 60}};
    curves.gpu.points = {{0, 45}, {100, 45}};

    FakeEc ec;
    FakeSensors sensors;
    sensors.gpu_is_present = true;
    sensors.cpu_temp = 55;
    sensors.gpu_temp = 55;
    cfc::Control control(cfg, ec, sensors, &curves);
    std::string err;
    check(control.probe(&err), "probe for hot curve-update case");
    control.start();
    const bool running = wait_until(
        [&] { return ec.speed(1) == 60 && ec.speed(2) == 45; }, 2500ms);
    check(running, "initial flat curves reach 60% CPU and 45% GPU");
    const auto before = control.snapshot();
    check(before.fans[0].temp == 55 && before.fans[1].temp == 55,
          "snapshot has cached CPU/GPU temperatures before the settings change");

    // Simulate Engine::update_curves(): stop workers without touching the EC,
    // change the rules, reset transient latches, then restart immediately.
    control.stop();
    const auto cpu_history_before = ec.history(1).size();
    const auto gpu_history_before = ec.history(2).size();
    curves.cpu.points = {{0, 70}, {100, 70}};
    curves.gpu.points = {{0, 50}, {100, 50}};
    control.prepare_for_curves_update(curves.fan_assist);
    const auto cached = control.snapshot();
    check(cached.fans[0].temp == 55 && cached.fans[1].temp == 55 &&
              cached.fans[0].speed == 60 && cached.fans[1].speed == 45,
          "hot update keeps cached temperatures and last fan duties");
    control.start(true);
    const bool updated = wait_until(
        [&] { return ec.speed(1) == 70 && ec.speed(2) == 50; }, 800ms);
    check(updated, "immediate re-sample applies the new flat curves promptly");
    const auto cpu_history = ec.history(1);
    const auto gpu_history = ec.history(2);
    check(std::all_of(cpu_history.begin() + cpu_history_before, cpu_history.end(),
                      [](int speed) { return speed >= 60; }) &&
              std::all_of(gpu_history.begin() + gpu_history_before, gpu_history.end(),
                          [](int speed) { return speed >= 45; }),
          "hot update never drops either fan back to the 20% initial duty");
    const auto after = control.snapshot();
    check(after.fans[0].temp == 55 && after.fans[1].temp == 55,
          "temperatures stay cached while the new settings take effect");
    control.stop();

    // A newly constructed Control (full Engine reload) can seed the same cache.
    FakeEc ec2;
    FakeSensors sensors2;
    cfc::Control reloaded(cfg, ec2, sensors2, &curves);
    reloaded.seed_snapshot(before);
    const auto seeded = reloaded.snapshot();
    check(seeded.fans[0].temp == 55 && seeded.fans[1].temp == 55 &&
              seeded.fans[0].speed == 60 && seeded.fans[1].speed == 45,
          "new Control seeds cached temperatures and duties across a full reload");

    // Fault latches and the last write error belong to the old lifecycle.
    cfc::Snapshot stale = before;
    stale.cpu_temp_fault = true;
    stale.gpu_temp_fault = true;
    stale.ec_unresponsive = true;
    stale.sensor_unresponsive = true;
    stale.auto_restore_failed = true;
    stale.fans[0].write_error = true;
    stale.fans[1].curve = &curves.gpu;
    stale.fans[1].curve_target = 45;
    FakeEc ec3;
    FakeSensors sensors3;
    cfc::Control reloaded_after_fault(cfg, ec3, sensors3, &curves);
    reloaded_after_fault.seed_snapshot(stale);
    const auto cleaned = reloaded_after_fault.snapshot();
    check(!cleaned.cpu_temp_fault && !cleaned.gpu_temp_fault && !cleaned.ec_unresponsive &&
              !cleaned.sensor_unresponsive && !cleaned.auto_restore_failed &&
              !cleaned.fans[0].write_error && cleaned.fans[1].curve == nullptr &&
              cleaned.fans[1].curve_target == -1 && cleaned.fans[0].speed == 60,
          "seeding after a fault clears every stale fault/error latch but keeps cached readings");
}

void test_hot_update_preserves_active_force_cooling() {
    const auto cfg = make_config(200);
    auto curves = cfc::default_curves();
    curves.interval_sec = 1;
    curves.rate_limit = false;
    curves.show_rpm = false;
    curves.show_power = false;
    curves.force_cooling.enabled = true;
    curves.force_cooling.target_temp = 60;

    FakeEc ec;
    FakeSensors sensors;
    sensors.cpu_temp = 70;
    cfc::Control control(cfg, ec, sensors, &curves);
    std::string err;
    check(control.probe(&err), "probe for Force Cooling hot-update preservation");
    control.start(true);
    const bool active = wait_until(
        [&] {
            const auto snap = control.snapshot();
            return snap.policy.force_cooling && snap.fans[0].speed == 100 &&
                   snap.fans[1].speed == 100;
        },
        1500ms);
    check(active, "hot-update preservation starts from an active Force Cooling run");

    const auto previous_assist = curves.fan_assist;
    control.stop();
    // Change unrelated curve points only, as the curve editor does on save.
    curves.cpu.points = {{0, 55}, {100, 55}};
    control.prepare_for_curves_update(previous_assist);
    check(control.snapshot().policy.force_cooling &&
              !control.snapshot().policy.force_cooling_finished,
          "ordinary curve update preserves the active Force Cooling latch");
    const auto before = ec.history(1).size();
    control.start(true);
    const bool resampled = wait_until(
        [&] {
            const auto snap = control.snapshot();
            return snap.policy.force_cooling && snap.fans[0].base_target == 55;
        },
        1500ms);
    const auto after = ec.history(1);
    check(resampled && ec.speed(1) == 100 &&
              std::all_of(after.begin() + before, after.end(),
                          [](int speed) { return speed == 100; }),
          "new curve is evaluated while the active override keeps both fans at 100%");

    // Actually disabling Force Cooling in the new settings must clear its latch.
    control.stop();
    curves.force_cooling.enabled = false;
    control.prepare_for_curves_update(previous_assist);
    check(!control.snapshot().policy.force_cooling &&
              !control.snapshot().policy.force_cooling_finished,
          "disabling Force Cooling clears its latch on the hot update");
    control.start(true);
    const bool released = wait_until([&] { return ec.speed(1) == 55; }, 1500ms);
    check(released && !control.snapshot().policy.force_cooling,
          "disabled Force Cooling returns to the new curve target");
    control.stop();

    // Regression for re-arming after an auto-finished run. The UI persists the
    // off state, but the still-running Engine keeps its runtime copy enabled
    // until the next hot update. A fresh manual click must clear the completed
    // latch even though both runtime and new request read enabled=true.
    curves.force_cooling.enabled = true;
    sensors.cpu_temp = 70;
    control.start(true);
    const bool active_again = wait_until(
        [&] { return control.snapshot().policy.force_cooling; }, 1500ms);
    check(active_again, "a new manual request starts a fresh Force Cooling run");
    sensors.cpu_temp = 50;
    const bool auto_finished = wait_until(
        [&] { return control.snapshot().policy.force_cooling_finished; }, 1800ms);
    check(auto_finished && !control.snapshot().policy.force_cooling,
          "a cooling run below target reaches the finished latch");
    control.stop();
    sensors.cpu_temp = 70;
    control.prepare_for_curves_update(previous_assist, true);
    const auto rearmed = control.snapshot();
    check(!rearmed.policy.force_cooling && !rearmed.policy.force_cooling_finished,
          "manual re-enable clears the finished latch before the temperature check");
    control.start(true);
    const bool active_once_more = wait_until(
        [&] { return control.snapshot().policy.force_cooling; }, 1500ms);
    check(active_once_more,
          "re-enabled Force Cooling activates after a fresh above-target reading");
    control.stop();
}

void test_gpu_timeout_does_not_extend_power_history() {
    const auto cfg = make_config(500);
    auto curves = cfc::default_curves();
    curves.interval_sec = 1;
    curves.show_rpm = false;
    curves.show_power = false;

    FakeEc ec;
    FakeSensors sensors;
    sensors.gpu_is_present = true;
    sensors.gpu_temp = 50;
    sensors.gpu_power = 10.0;
    cfc::Control control(cfg, ec, sensors, &curves);
    std::string err;
    check(control.probe(&err), "probe for GPU timeout power-history case");
    control.start(true);
    const bool first = wait_until(
        [&] {
            const auto snap = control.snapshot();
            return snap.gpu_mode && snap.fans[1].avg_power > 9.5;
        },
        2000ms);
    check(first, "first real GPU meter reading enters the power history");

    sensors.gpu_power = 30.0;
    const bool mixed = wait_until(
        [&] {
            const auto snap = control.snapshot();
            return snap.gpu_mode && std::abs(snap.fans[1].avg_power - 20.0) < 0.05;
        },
        2200ms);
    check(mixed, "fresh 10 W then 30 W readings average to 20 W");

    const int calls_before_timeout = sensors.gpu_meter_calls.load();
    sensors.gpu_meter_timeout = true;
    const bool timed_out = wait_until(
        [&] { return sensors.gpu_meter_calls.load() >= calls_before_timeout + 2; }, 3200ms);
    const auto snap = control.snapshot();
    check(timed_out && std::abs(snap.fans[1].avg_power - 20.0) < 0.05,
          "timed-out GPU meter keeps cached display power but never appends it as fresh history");
    control.stop();
}

void test_curve_control_without_energy_counter() {
    const auto cfg = make_config(200);
    auto curves = cfc::default_curves();
    FakeEc ec;
    FakeSensors sensors;
    sensors.energy_available = false;
    cfc::Control control(cfg, ec, sensors, &curves);
    std::string err;
    check(control.probe(&err), "curve control probes without a package-energy counter");
    control.start(true);
    const bool sampled = wait_until(
        [&] { return control.snapshot().fans[0].temp == 50; }, 1200ms);
    const auto snap = control.snapshot();
    check(sampled && !snap.fans[0].write_error && !snap.fans[1].write_error,
          "curve control runs normally when CPU power telemetry is unavailable");
    control.stop();
}

void test_initial_write_failure_retries_and_clears_error() {
    const auto cfg = make_config(200);
    auto curves = cfc::default_curves();
    curves.interval_sec = 1;
    curves.show_rpm = false;
    curves.show_power = false;
    FakeEc ec;
    FakeSensors sensors;
    ec.fail_writes = true;
    cfc::Control control(cfg, ec, sensors, &curves);
    std::string err;
    check(control.probe(&err), "probe for initial EC write failure case");
    control.start(true);
    const bool failed = wait_until(
        [&] {
            const auto snap = control.snapshot();
            return snap.fans[0].write_error && snap.fans[1].write_error;
        },
        1000ms);
    check(failed && ec.history(1).empty() && ec.history(2).empty(),
          "initial EC write failures are reported in the snapshot without killing the threads");
    ec.fail_writes = false;
    const bool recovered = wait_until(
        [&] {
            const auto snap = control.snapshot();
            return !snap.fans[0].write_error && !snap.fans[1].write_error &&
                   !ec.history(1).empty() && !ec.history(2).empty();
        },
        2500ms);
    check(recovered, "initial write retries recover and clear the error once EC accepts a duty");
    control.stop();
}

void test_force_cooling_keeps_fresh_gpu_metering() {
    const auto cfg = make_config(100);
    auto curves = cfc::default_curves();
    curves.interval_sec = 1;
    curves.show_rpm = false;
    curves.show_power = false;
    curves.force_cooling.enabled = true;
    curves.force_cooling.target_temp = 60;

    auto settings = cfg;
    settings.gpu_detect.enabled = true;
    settings.gpu_detect.sleep_temp = 60;
    settings.gpu_detect.delay_ms = 30000;
    FakeEc ec;
    FakeSensors sensors;
    sensors.cpu_temp = 70;
    sensors.gpu_is_present = true;
    sensors.gpu_temp = 50;
    sensors.gpu_util = 0;
    sensors.gpu_clients_in_use = false; // idle detection would normally pause nvidia-smi
    cfc::Control control(settings, ec, sensors, &curves);
    std::string err;
    check(control.probe(&err), "probe for Force Cooling GPU freshness case");
    control.start(true);
    const bool active = wait_until(
        [&] {
            const auto snap = control.snapshot();
            return snap.policy.force_cooling && snap.gpu_mode;
        },
        1000ms);
    std::this_thread::sleep_for(1150ms);
    const auto snap = control.snapshot();
    check(active && snap.gpu_mode && snap.policy.force_cooling &&
              sensors.gpu_client_reads.load() == 0 && sensors.gpu_meter_calls.load() >= 2,
          "Force Cooling keeps querying fresh GPU readings instead of entering idle-pause");
    control.stop();
}

void test_cpu_power_baseline_survives_read_failures() {
    const auto cfg = make_config(200);
    auto curves = cfc::default_curves();
    curves.interval_sec = 1;
    curves.show_rpm = false;
    curves.show_power = true;
    FakeEc ec;
    FakeSensors sensors;
    sensors.cpu_temp = 50;
    cfc::Control control(cfg, ec, sensors, &curves);
    std::string err;
    check(control.probe(&err), "probe for CPU power baseline case");
    control.start();
    const bool first = wait_until(
        [&] { return control.snapshot().fans[0].avg_power > 1.5; }, 2200ms);
    check(first, "first valid CPU energy delta produces a power reading");
    const int reads_before_failure = sensors.cpu_reads.load();
    sensors.energy_fail = true;
    const bool failed = wait_until(
        [&] { return sensors.cpu_reads.load() >= reads_before_failure + 1; }, 1800ms);
    sensors.energy_fail = false;
    const bool recovered = wait_until(
        [&] {
            const auto snap = control.snapshot();
            return sensors.cpu_reads.load() >= reads_before_failure + 2 &&
                   snap.fans[0].avg_power > 0.0 && snap.fans[0].avg_power < 1.8;
        },
        2200ms);
    check(failed && recovered,
          "energy and timestamp baselines advance together so a failed read does not inflate power");
    control.stop();
}

void test_cpu_temperature_fault_hands_fans_back_to_auto() {
    const auto cfg = make_config(200);
    auto curves = cfc::default_curves();
    curves.interval_sec = 1;
    curves.show_rpm = false;
    curves.show_power = false;
    FakeEc ec;
    FakeSensors sensors;
    sensors.cpu_temp = 70;
    cfc::Control control(cfg, ec, sensors, &curves);
    std::string err;
    check(control.probe(&err), "probe for CPU temperature fault case");
    control.start(true);
    const bool sampled =
        wait_until([&] { return control.snapshot().fans[0].temp == 70; }, 1200ms);
    check(sampled, "CPU temperature sampling works before the fault");

    sensors.cpu_temp_fail = true;
    int reads = sensors.cpu_reads.load();
    const bool two_failures = wait_until(
        [&] { return sensors.cpu_reads.load() >= reads + 2; }, 2600ms);
    std::this_thread::sleep_for(80ms);
    check(two_failures && !control.snapshot().cpu_temp_fault &&
              control.snapshot().fans[0].temp == 70,
          "brief CPU temperature failures retain the last good reading during the grace window");
    sensors.cpu_temp_fail = false;
    const bool resumed = wait_until(
        [&] { return sensors.cpu_reads.load() >= reads + 3; }, 1800ms);
    check(resumed && !control.snapshot().cpu_temp_fault && !ec.is_auto(1),
          "a fresh reading resets the failure counter and normal curve control continues");

    reads = sensors.cpu_reads.load();
    ec.auto_fail_remaining[0] = 2;
    ec.auto_fail_remaining[1] = 1;
    sensors.cpu_temp_fail = true;
    const bool faulted = wait_until(
        [&] { return control.snapshot().cpu_temp_fault; }, 4500ms);
    const bool auto_returned = wait_until(
        [&] { return ec.is_auto(1) && ec.is_auto(2); }, 1500ms);
    check(faulted && auto_returned && !control.snapshot().auto_restore_failed &&
              ec.auto_calls(1) >= 3 && ec.auto_calls(2) >= 2,
          "CPU sensor fault retries EC auto per fan and reports successful recovery");
    const auto count1 = ec.history(1).size();
    const auto count2 = ec.history(2).size();
    std::this_thread::sleep_for(300ms);
    check(ec.history(1).size() == count1 && ec.history(2).size() == count2 &&
              control.snapshot().cpu_temp_fault,
          "fan threads stop writing after the sensor fault latch");
    control.stop();
}

void test_stale_gpu_meter_cannot_enter_idle_pause() {
    const auto cfg = make_config(200);
    auto settings = cfg;
    settings.gpu_detect.enabled = true;
    settings.gpu_detect.sleep_temp = 60;
    settings.gpu_detect.delay_ms = 30000;
    auto curves = cfc::default_curves();
    curves.interval_sec = 1;
    curves.show_rpm = false;
    curves.show_power = false;
    FakeEc ec;
    FakeSensors sensors;
    sensors.gpu_is_present = true;
    sensors.gpu_temp = 50;
    sensors.gpu_util = 0;
    sensors.gpu_clients_in_use = false;
    sensors.gpu_meter_timeout = true;
    cfc::Control control(settings, ec, sensors, &curves);
    cfc::Snapshot previous{};
    previous.gpu_mode = true;
    previous.fans[0].temp = 55;
    previous.fans[1].temp = 50;
    control.seed_snapshot(previous);
    std::string err;
    check(control.probe(&err), "probe for stale GPU idle-pause case");
    control.start(true);
    const bool timed_out_twice = wait_until(
        [&] { return sensors.gpu_meter_calls.load() >= 2; }, 2200ms);
    std::this_thread::sleep_for(80ms);
    check(timed_out_twice && control.snapshot().gpu_mode &&
              sensors.gpu_client_reads.load() == 0 && !ec.is_auto(1),
          "timed-out GPU meter readings never enter idle pause or trigger a process query");
    control.stop();
}

void test_gpu_temperature_fault_and_restore_failure_are_reported() {
    const auto cfg = make_config(200);
    auto curves = cfc::default_curves();
    curves.interval_sec = 1;
    curves.show_rpm = false;
    curves.show_power = false;
    FakeEc ec;
    FakeSensors sensors;
    sensors.gpu_is_present = true;
    sensors.gpu_temp = 70;
    sensors.gpu_meter_timeout = true;
    ec.auto_fail_remaining[1] = 3; // fan 2 rejects all three Control retries
    cfc::Control control(cfg, ec, sensors, &curves);
    std::string err;
    check(control.probe(&err), "probe for persistent GPU meter failure case");
    control.start(true);
    const bool faulted = wait_until(
        [&] { return control.snapshot().gpu_temp_fault; }, 3800ms);
    const bool result_ready = wait_until(
        [&] { return control.snapshot().auto_restore_failed; }, 1200ms);
    const auto snap = control.snapshot();
    check(faulted && result_ready && !snap.cpu_temp_fault && ec.is_auto(1) &&
              !ec.is_auto(2) && ec.auto_calls(2) == 3,
          "sustained GPU meter failures halt control, retry each fan, and report auto-restore failure");
    control.stop();
}

void test_gpu_idle_pause_does_not_count_as_failure() {
    const auto cfg = make_config(200);
    auto settings = cfg;
    settings.gpu_detect.enabled = true;
    settings.gpu_detect.sleep_temp = 60;
    settings.gpu_detect.delay_ms = 30000;
    auto curves = cfc::default_curves();
    curves.interval_sec = 1;
    curves.show_rpm = false;
    curves.show_power = false;
    FakeEc ec;
    FakeSensors sensors;
    sensors.gpu_is_present = true;
    sensors.gpu_temp = 50;
    sensors.gpu_util = 0;
    sensors.gpu_clients_in_use = false;
    cfc::Control control(settings, ec, sensors, &curves);
    std::string err;
    check(control.probe(&err), "probe for intentional GPU idle pause case");
    control.start(true);
    const bool paused = wait_until(
        [&] {
            const auto snap = control.snapshot();
            return !snap.gpu_mode && sensors.gpu_client_reads.load() == 1;
        },
        1200ms);
    std::this_thread::sleep_for(1150ms);
    const auto snap = control.snapshot();
    check(paused && sensors.gpu_meter_calls.load() == 1 && !snap.gpu_temp_fault &&
              !snap.cpu_temp_fault && !ec.is_auto(1),
          "intentional idle pause skips GPU metering without counting failures or faulting");
    control.stop();
}

void test_timed_ec_bounds_blocked_calls() {
    auto shared = std::make_shared<BlockingEc::Shared>();
    auto timed = cfc::make_timed_ec(std::make_unique<BlockingEc>(shared),
                                    std::chrono::milliseconds(80));
    const auto started = Clock::now();
    const int result = timed->set_speed(1, 50);
    const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - started);
    check(result == cfc::kEcTimeout && elapsed >= std::chrono::milliseconds(60) &&
              elapsed < std::chrono::milliseconds(900) && timed->unresponsive(),
          "a blocked EC write returns kEcTimeout at its deadline and marks the backend unresponsive");
    std::weak_ptr<BlockingEc::Shared> observed = shared;
    const auto destroy_started = Clock::now();
    timed.reset();
    const auto destroy_elapsed =
        std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - destroy_started);
    check(destroy_elapsed < std::chrono::milliseconds(500),
          "destroying a timed wrapper does not join a permanently blocked native call");
    shared->release = true;
    shared->cv.notify_all();
    shared.reset();
    const bool released = wait_until([&] { return observed.expired(); }, 1800ms);
    check(released, "the detached I/O worker releases its backend after the stuck call eventually returns");
}

// H-03 regression: set_auto is the safety hand-back and must not be refused by
// the unresponsive latch. Once the stuck native call finally returns, the
// queued set_auto request is delivered to the backend instead of failing fast.
void test_set_auto_bypasses_unresponsive_latch() {
    auto shared = std::make_shared<BlockingEc::Shared>();
    auto timed = cfc::make_timed_ec(std::make_unique<BlockingEc>(shared),
                                    std::chrono::milliseconds(80));
    const int result = timed->set_speed(1, 50);
    check(result == cfc::kEcTimeout && timed->unresponsive() &&
              shared->auto_calls.load() == 0,
          "a blocked write marks the backend unresponsive before the auto hand-back");
    shared->release = true;
    shared->cv.notify_all();
    const auto auto_started = Clock::now();
    const int auto_result = timed->set_auto(1);
    const auto auto_elapsed =
        std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - auto_started);
    check(auto_result == 0 && shared->auto_calls.load() == 1 &&
              auto_elapsed < std::chrono::milliseconds(2000),
          "set_auto bypasses the unresponsive latch and reaches the backend after the stuck call returns");
}

void test_control_latches_ec_timeout_without_hanging() {
    const auto cfg = make_config(200);
    auto curves = cfc::default_curves();
    curves.interval_sec = 1;
    curves.show_rpm = false;
    curves.show_power = false;
    auto shared = std::make_shared<BlockingEc::Shared>();
    auto timed = cfc::make_timed_ec(std::make_unique<BlockingEc>(shared),
                                    std::chrono::milliseconds(100));
    FakeSensors sensors;
    cfc::Control control(cfg, *timed, sensors, &curves);
    std::string err;
    check(control.probe(&err), "probe for blocked EC integration case");
    control.start(true);
    const bool latched = wait_until(
        [&] { return control.snapshot().ec_unresponsive; }, 1300ms);
    check(latched && timed->unresponsive(),
          "fan threads latch EC unresponsiveness after bounded timeouts");
    const auto stop_started = Clock::now();
    control.stop();
    const auto stop_elapsed =
        std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - stop_started);
    check(stop_elapsed < std::chrono::milliseconds(1200),
          "Control::stop returns promptly even while the underlying EC call is stuck");
    // Emergency hand-back bypasses the latch; releasing the stuck call lets the
    // queued set_auto reach the backend so the Engine/UI can report a confirmed
    // or failed hand-back instead of giving up without trying.
    shared->release = true;
    shared->cv.notify_all();
    const int auto_result = timed->set_auto(1);
    check(auto_result == 0 && shared->auto_calls.load() >= 1,
          "auto recovery bypasses the unresponsive latch and is delivered once the stuck call returns");
}

void test_timed_sensors_bounds_hung_msr_or_nvml_call() {
    auto shared = std::make_shared<BlockingEc::Shared>();
    auto timed = cfc::make_timed_sensors(
        std::make_unique<BlockingSensors>(shared), std::chrono::milliseconds(80), false);
    std::string err;
    check(timed->open(&err) && !timed->gpu_present() &&
              timed->temp_source_name() == "blocking-sensor",
          "timed sensors forward open metadata through the bounded worker");
    const auto started = Clock::now();
    const auto temperature = timed->cpu_temp_c();
    const auto elapsed =
        std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - started);
    check(!temperature && timed->unresponsive() && elapsed >= std::chrono::milliseconds(60) &&
              elapsed < std::chrono::milliseconds(900),
          "a blocked MSR/NVML sensor call returns no reading at its deadline and marks sensors unresponsive");
    const auto next_started = Clock::now();
    cfc::GpuMeter meter;
    const auto status = timed->gpu_meter(&meter);
    check(status == cfc::QueryStatus::Timeout &&
              std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - next_started) <
                  std::chrono::milliseconds(200),
          "later sensor calls fail fast after the backend is unresponsive");
    std::weak_ptr<BlockingEc::Shared> observed = shared;
    const auto destroy_started = Clock::now();
    timed.reset();
    check(std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - destroy_started) <
              std::chrono::milliseconds(500),
          "destroying timed sensors does not join a blocked native sensor call");
    shared->release = true;
    shared->cv.notify_all();
    shared.reset();
    check(wait_until([&] { return observed.expired(); }, 1800ms),
          "the detached sensor worker releases its backend after the blocked call returns");
}

void test_control_latches_hung_sensor_without_hanging() {
    const auto cfg = make_config(200);
    auto curves = cfc::default_curves();
    curves.interval_sec = 1;
    curves.show_rpm = false;
    curves.show_power = false;
    auto shared = std::make_shared<BlockingEc::Shared>();
    shared->block_enabled = false;
    auto timed = cfc::make_timed_sensors(
        std::make_unique<BlockingSensors>(shared), std::chrono::milliseconds(100), false);
    FakeEc ec;
    cfc::Control control(cfg, ec, *timed, &curves);
    std::string err;
    check(control.probe(&err), "probe for blocked sensor integration case");
    shared->block_enabled = true;
    control.start(true);
    const bool latched = wait_until(
        [&] { return control.snapshot().sensor_unresponsive; }, 1300ms);
    check(latched && timed->unresponsive() && !control.snapshot().ec_unresponsive,
          "sampler latches sensor unresponsiveness separately from EC faults");
    const auto stop_started = Clock::now();
    control.stop();
    check(std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - stop_started) <
              std::chrono::milliseconds(1200),
          "Control::stop returns promptly while an MSR/NVML sensor call is blocked");
    shared->release = true;
    shared->cv.notify_all();
}

void test_fan_assist_raises_auxiliary_fan_only() {
    const auto cfg = make_config(200);
    auto curves = cfc::default_curves();
    curves.interval_sec = 1;
    curves.rate_limit = false;
    curves.show_rpm = false;
    curves.show_power = false;
    curves.cpu.points = {{0, 100}, {100, 100}}; // unassisted CPU fan at 100%
    curves.gpu.points = {{0, 40}, {100, 40}};   // cool GPU fan's own curve is 40%
    curves.fan_assist.enabled = true;
    curves.fan_assist.cpu_to_gpu = true;
    curves.fan_assist.gpu_to_cpu = true;
    curves.fan_assist.cpu_temp_trigger = 85;
    curves.fan_assist.gpu_assist_max_temp = 70;
    curves.fan_assist.trigger_delay_ms = 0;
    curves.fan_assist.release_delay_ms = 0;

    FakeEc ec;
    FakeSensors sensors;
    sensors.gpu_is_present = true;
    sensors.cpu_temp = 90;
    sensors.gpu_temp = 50;
    sensors.gpu_util = 30; // busy, so no idle-pause transition in this test
    cfc::Control control(cfg, ec, sensors, &curves);
    std::string err;
    check(control.probe(&err), "probe for Fan Assist integration case");
    control.start();
    const bool base_reached = ec.wait_for_speed(1, 100, 2500ms) &&
                              ec.wait_for_speed(2, 40, 500ms);
    check(base_reached, "unassisted curve targets are applied before Fan Assist");
    const bool assisted = ec.wait_for_speed(2, 55, 3500ms);
    const auto snap = control.snapshot();
    check(assisted,
          "CPU->GPU Fan Assist adds +15 PWM points to the cool GPU fan's 40% curve");
    check(snap.policy.assist_active[1] && snap.policy.assist_add[1] == 15 &&
              !snap.policy.assist_active[0] && snap.policy.assist_add[0] == 0,
          "Fan Assist policy is directional and publishes its active tier");
    check(ec.speed(1) == 100, "Fan Assist never lowers the primary CPU fan's target");
    control.stop();
}

void test_display_worker_is_visible_only() {
    namespace pch = cfc::pch;
    namespace disk = cfc::disk;
    namespace power = cfc::power;
    pch::g_fake_pch_reads = 0;
    disk::g_fake_disk_reads = 0;
    power::g_fake_pcie_reads = 0;

    auto curves = cfc::default_curves();
    curves.show_pch = true;
    curves.show_disk = true;
    curves.pch_refresh_ms = 50;
    curves.disk_refresh_ms = 60;

    cfc::DisplaySensors display;
    display.configure(curves);
    std::this_thread::sleep_for(200ms);
    check(pch::g_fake_pch_reads.load() == 0 && disk::g_fake_disk_reads.load() == 0 &&
              power::g_fake_pcie_reads.load() == 0,
          "display worker performs no sensor reads before the window is visible");

    display.set_visible(true);
    const bool initial_published = wait_until(
        [&] {
            const auto snap = display.snapshot();
            return pch::g_fake_pch_reads.load() >= 1 && disk::g_fake_disk_reads.load() >= 1 &&
                   power::g_fake_pcie_reads.load() >= 1 && snap.pch_ok && snap.pch_c == 77 &&
                   snap.disks.size() == 1 && snap.disks[0].celsius == 48 && snap.pcie_on;
        },
        1000ms);
    check(initial_published,
          "visible display worker publishes independent PCH, disk and PCIe snapshots");

    const int pch_before = pch::g_fake_pch_reads.load();
    const bool refreshed = wait_until(
        [&] { return pch::g_fake_pch_reads.load() >= pch_before + 2; }, 1000ms);
    check(refreshed, "visible display worker respects the configured refresh interval");

    display.set_visible(false);
    std::this_thread::sleep_for(100ms); // allow any already-started read to finish
    const int pch_hidden = pch::g_fake_pch_reads.load();
    const int disk_hidden = disk::g_fake_disk_reads.load();
    const int pcie_hidden = power::g_fake_pcie_reads.load();
    std::this_thread::sleep_for(240ms);
    check(pch::g_fake_pch_reads.load() == pch_hidden &&
              disk::g_fake_disk_reads.load() == disk_hidden &&
              power::g_fake_pcie_reads.load() == pcie_hidden,
          "hidden display worker performs no PCH, disk or PCIe polling");

    display.set_visible(true);
    const bool shown_again = wait_until(
        [&] {
            return pch::g_fake_pch_reads.load() > pch_hidden &&
                   disk::g_fake_disk_reads.load() > disk_hidden &&
                   power::g_fake_pcie_reads.load() > pcie_hidden;
        },
        1000ms);
    check(shown_again, "re-showing the window refreshes all display sensors immediately");
    display.stop();
}

void test_display_configure_ignores_non_display_changes() {
    namespace pch = cfc::pch;
    namespace disk = cfc::disk;
    namespace power = cfc::power;
    pch::g_fake_pch_reads = 0;
    disk::g_fake_disk_reads = 0;
    power::g_fake_pcie_reads = 0;
    auto curves = cfc::default_curves();
    curves.pch_refresh_ms = 5000;
    curves.disk_refresh_ms = 5000;
    cfc::DisplaySensors display;
    display.configure(curves);
    display.set_visible(true);
    const bool initial = wait_until(
        [&] { return pch::g_fake_pch_reads.load() == 1 && disk::g_fake_disk_reads.load() == 1; },
        1000ms);
    curves.fan_assist.enabled = true;
    curves.force_cooling.target_temp = 72;
    display.configure(curves);
    std::this_thread::sleep_for(200ms);
    check(initial && pch::g_fake_pch_reads.load() == 1 && disk::g_fake_disk_reads.load() == 1 &&
              power::g_fake_pcie_reads.load() == 1,
          "configure ignores non-display policy changes and does not force sensor polling");
    display.stop();
}

// Regression for v2.17.5: an unbraced `if` made TimedSensors::gpu_meter and
// gpu_clients always return Timeout, even when the inner sensors answered Ok.
void test_timed_sensors_forward_gpu_readings() {
    auto timed = cfc::make_timed_sensors(std::make_unique<OkSensors>(),
                                         std::chrono::milliseconds(500), false);
    std::string err;
    check(timed->open(&err) && timed->gpu_present() && timed->cpu_temp_c() == 52,
          "timed sensors answer open and plain readings successfully");
    cfc::GpuMeter meter{};
    const auto meter_status = timed->gpu_meter(&meter);
    check(meter_status == cfc::QueryStatus::Ok && meter.temp_c == 63 &&
              meter.power_w == 41.5 && meter.util_pct == 35 && meter.util_valid,
          "timed sensors forward a successful GPU meter reading instead of timing out");
    cfc::GpuProcList procs{};
    const auto clients_status = timed->gpu_clients({"self.exe"}, &procs);
    check(clients_status == cfc::QueryStatus::Ok && procs.in_use && procs.names.size() == 2 &&
              procs.names[0] == "render.exe" && !timed->unresponsive(),
          "timed sensors forward a successful GPU process query");

    // Unknown utilization must survive the wrapper untouched.
    auto unknown = std::make_unique<OkSensors>();
    unknown->util_valid = false;
    auto timed_unknown = cfc::make_timed_sensors(std::move(unknown),
                                                 std::chrono::milliseconds(500), false);
    check(timed_unknown->open(&err), "unknown-util timed sensors open");
    cfc::GpuMeter unknown_meter{};
    check(timed_unknown->gpu_meter(&unknown_meter) == cfc::QueryStatus::Ok &&
              !unknown_meter.util_valid && unknown_meter.temp_c == 63,
          "timed sensors preserve an unknown-utilization meter reading");

    // A failed (not hung) GPU answer passes through as Failed, not Timeout.
    auto failing = std::make_unique<OkSensors>();
    failing->fail_gpu = true;
    auto timed_fail = cfc::make_timed_sensors(std::move(failing),
                                              std::chrono::milliseconds(500), false);
    check(timed_fail->open(&err), "failing-GPU timed sensors open");
    cfc::GpuMeter failed_meter{};
    cfc::GpuProcList failed_procs{};
    check(timed_fail->gpu_meter(&failed_meter) == cfc::QueryStatus::Failed &&
              timed_fail->gpu_clients({}, &failed_procs) == cfc::QueryStatus::Failed,
          "timed sensors pass a Failed GPU answer through as Failed, not Timeout");
}

void test_sensor_timeout_latch_blocks_later_reloads() {
    cfc::reset_sensor_timeout_latch_for_testing();
    auto shared = std::make_shared<BlockingEc::Shared>();
    auto timed = cfc::make_timed_sensors(
        std::make_unique<BlockingSensors>(shared), std::chrono::milliseconds(80), true);
    std::string err;
    check(timed->open(&err), "process-lifetime latch case opens before the timeout");
    const auto temperature = timed->cpu_temp_c();
    const bool latched_timeout = !temperature && timed->unresponsive();

    // With the default process_lifetime_latch=true a later reload must get the
    // unavailable backend instead of constructing a new worker.
    auto later = cfc::make_timed_sensors(std::make_unique<OkSensors>(),
                                         std::chrono::milliseconds(500));
    err.clear();
    const bool refused = !later->open(&err) && err.find("重启") != std::string::npos &&
                         later->unresponsive();
    // Clear the latch before asserting so a failure can never leak into other tests.
    cfc::reset_sensor_timeout_latch_for_testing();
    auto recovered = cfc::make_timed_sensors(std::make_unique<OkSensors>(),
                                             std::chrono::milliseconds(500));
    err.clear();
    const bool recovered_ok = recovered->open(&err);
    check(latched_timeout && refused && recovered_ok,
          "a real sensor timeout poisons the process-lifetime latch and later reloads are refused until reset");
    shared->release = true;
    shared->cv.notify_all();
    timed.reset();
}

void test_unknown_gpu_utilization_is_not_treated_as_idle() {
    const auto cfg = make_config(200);
    auto settings = cfg;
    settings.gpu_detect.enabled = true;
    settings.gpu_detect.sleep_temp = 60;
    settings.gpu_detect.delay_ms = 30000;
    auto curves = cfc::default_curves();
    curves.interval_sec = 1;
    curves.show_rpm = false;
    curves.show_power = false;
    FakeEc ec;
    FakeSensors sensors;
    sensors.gpu_is_present = true;
    sensors.gpu_temp = 50;
    sensors.gpu_util = 0;
    sensors.gpu_util_valid = false;
    sensors.gpu_clients_in_use = false;
    cfc::Control control(settings, ec, sensors, &curves);
    std::string err;
    check(control.probe(&err), "probe for unknown GPU utilization case");
    control.start(true);
    const bool sampled = wait_until([&] { return sensors.gpu_meter_calls.load() >= 1; }, 1200ms);
    std::this_thread::sleep_for(1150ms);
    const auto snap = control.snapshot();
    check(sampled && snap.gpu_mode && sensors.gpu_client_reads.load() == 0 &&
              sensors.gpu_meter_calls.load() >= 2 && !snap.gpu_temp_fault && !ec.is_auto(1),
          "unknown GPU utilization is not treated as idle: no pause, no client query, no fault");
    control.stop();
}

class EngineFakeEc final : public cfc::IEc {
public:
    bool init(std::string*) override { return true; }
    int set_speed(int fan, int) override {
        if (fan == 1 || fan == 2)
            speed_writes.fetch_add(1);
        return 0;
    }
    int set_auto(int) override {
        auto_calls.fetch_add(1);
        return 0;
    }
    bool read_rpms(int* fan1_rpm, int* fan2_rpm) override {
        if (!fan1_rpm || !fan2_rpm)
            return false;
        *fan1_rpm = 1000;
        *fan2_rpm = 1100;
        return true;
    }
    const char* backend() const override { return "fake-engine"; }
    std::atomic<int> speed_writes{0};
    std::atomic<int> auto_calls{0};
};

class EngineFakeSensors final : public cfc::ISensors {
public:
    bool open(std::string*) override { return true; }
    std::optional<int> cpu_temp_c() override {
        if (fail_cpu.load())
            return std::nullopt;
        return temp.load();
    }
    std::optional<std::uint64_t> cpu_energy_uj() override { return std::nullopt; }
    bool gpu_present() const override { return false; }
    cfc::QueryStatus gpu_meter(cfc::GpuMeter*) override { return cfc::QueryStatus::Failed; }
    cfc::QueryStatus gpu_clients(const std::vector<std::string>&,
                                 cfc::GpuProcList*) override {
        return cfc::QueryStatus::Failed;
    }
    std::string temp_source_name() const override { return "FAKE"; }
    std::atomic<int> temp{50};
    std::atomic<bool> fail_cpu{false};
};

// T-02 regression: once Control has latched a sensor fault, Engine::update_curves
// must return false with an error instead of restarting dead worker threads and
// reporting success while no fan duty is written.
void test_engine_rejects_hot_update_after_fault_latch() {
    const auto base = std::filesystem::temp_directory_path() / "cfc_control_tests" / "engine";
    std::error_code ec;
    std::filesystem::remove_all(base, ec);
    std::filesystem::create_directories(base, ec);
    const std::string config_path = (base / "config.toml").string();
    auto curves = cfc::default_curves();
    curves.interval_sec = 1;
    curves.show_rpm = false;
    curves.show_power = false;
    check(cfc::save_curves((base / "curve.toml").string(), curves),
          "engine fixture writes curve.toml");

    auto fake_ec = std::make_shared<EngineFakeEc>();
    auto fake_sensors = std::make_shared<EngineFakeSensors>();
    cfc::set_backend_factories(
        [fake_ec](const std::string&) -> std::shared_ptr<cfc::IEc> { return fake_ec; },
        [fake_sensors](const std::string&, const std::string&)
            -> std::shared_ptr<cfc::ISensors> { return fake_sensors; });
    cfc::Engine engine;
    std::string err;
    const bool started = engine.start(config_path, &err);
    check(started, "engine starts through injected backend factories");
    if (started) {
        const bool sampled = wait_until(
            [&] { return engine.snapshot().fans[0].temp == 50; }, 2500ms);
        check(sampled, "engine samples the injected CPU temperature");
        std::string update_err;
        check(engine.update_curves(curves, &update_err) && update_err.empty(),
              "healthy engine accepts a hot curve update");
        fake_sensors->fail_cpu = true;
        const bool faulted = wait_until(
            [&] { return engine.snapshot().cpu_temp_fault; }, 6500ms);
        check(faulted, "repeated CPU temperature failures latch the Control fault");
        fake_sensors->fail_cpu = false;
        const auto writes_before = fake_ec->speed_writes.load();
        std::string hot_err;
        const bool hot = engine.update_curves(curves, &hot_err);
        check(!hot && !hot_err.empty() && engine.running() &&
                  engine.snapshot().cpu_temp_fault,
              "fault-latched engine rejects curve hot updates with an error instead of false success");
        std::this_thread::sleep_for(350ms);
        check(fake_ec->speed_writes.load() == writes_before,
              "rejected hot update never restarts the halted fan threads");
        engine.stop();
    }
    cfc::set_backend_factories({}, {});
    std::filesystem::remove_all(base, ec);
}

class ThrowingEc final : public cfc::IEc {
public:
    bool init(std::string*) override { return true; }
    int set_speed(int, int) override {
        if (throw_next.exchange(false))
            throw std::runtime_error("injected backend exception");
        return 0;
    }
    int set_auto(int) override { return 0; }
    bool read_rpms(int* f1, int* f2) override {
        if (!f1 || !f2)
            return false;
        *f1 = 1000;
        *f2 = 1100;
        return true;
    }
    const char* backend() const override { return "throwing"; }
    std::atomic<bool> throw_next{false};
};

// H-04 regression: an exception escaping the native backend must become an
// ordinary failed reply; it must not kill the I/O worker or look like a timeout.
void test_timed_ec_turns_exceptions_into_failed_replies() {
    auto inner = std::make_unique<ThrowingEc>();
    ThrowingEc* raw = inner.get();
    auto timed = cfc::make_timed_ec(std::move(inner), 200ms);
    raw->throw_next = true;
    const int first = timed->set_speed(1, 50);
    const int second = timed->set_speed(1, 50);
    check(first == -1 && second == 0 && !timed->unresponsive(),
          "a backend exception becomes a failed reply and later calls still work");
}

// S-02 regression: safety_temp (and Force Cooling) may reach 100% even when
// max_speed is configured lower; ordinary curve targets stay capped.
void test_safety_temperature_bypasses_max_speed() {
    auto cfg = make_config(200);
    cfg.cpu.max_speed = 50;
    cfg.gpu = cfg.cpu;
    cfg.gpu_cpu_only = cfg.cpu;
    auto curves = cfc::default_curves();
    curves.interval_sec = 1;
    curves.tick_ms = 50;
    curves.rate_limit = false;
    curves.show_rpm = false;
    curves.show_power = false;
    curves.cpu.safety_temp = 60;
    curves.gpu.safety_temp = 100;
    FakeEc ec;
    FakeSensors sensors;
    sensors.cpu_temp = 40;
    // Keep a present, cool dGPU so fan 2 follows the (non-safety) GPU curve;
    // on CPU-only machines fan 2 legitimately shares the CPU curve and safety.
    sensors.gpu_is_present = true;
    sensors.gpu_temp = 40;
    sensors.gpu_util = 10;
    cfc::Control control(cfg, ec, sensors, &curves);
    std::string err;
    check(control.probe(&err), "probe for safety-temperature cap case");
    control.start(true);
    const bool sampled = wait_until(
        [&] { return control.snapshot().fans[0].temp == 40 && control.snapshot().gpu_mode; },
        1500ms);
    check(sampled, "safety-temperature test samples the cool CPU/GPU readings");
    sensors.cpu_temp = 75;
    const bool hot = wait_until([&] { return ec.speed(1) == 100; }, 2000ms);
    check(hot && ec.speed(2) <= 50,
          "safety temperature forces 100% even when max_speed is 50%, while the cool fan stays capped");
    control.stop();
}

} // namespace

int main() {
    const auto dir = std::filesystem::temp_directory_path() / "cfc_control_tests";
    std::error_code ec;
    std::filesystem::create_directories(dir, ec);
    cfc::init_log((dir / "control_tests.log").string());
    cfc::set_level(cfc::Level::Norm);

    test_sampler_stop_is_prompt();
    test_rpm_reads_follow_display_setting();
    test_gpu_process_queries_are_throttled();
    test_curve_ramp_continues_until_target();
    test_force_cooling_checks_target_before_starting();
    test_force_cooling_overrides_rate_limit();
    test_curve_hot_update_keeps_snapshot_and_duties();
    test_hot_update_preserves_active_force_cooling();
    test_gpu_timeout_does_not_extend_power_history();
    test_curve_control_without_energy_counter();
    test_initial_write_failure_retries_and_clears_error();
    test_force_cooling_keeps_fresh_gpu_metering();
    test_cpu_power_baseline_survives_read_failures();
    test_cpu_temperature_fault_hands_fans_back_to_auto();
    test_stale_gpu_meter_cannot_enter_idle_pause();
    test_gpu_temperature_fault_and_restore_failure_are_reported();
    test_gpu_idle_pause_does_not_count_as_failure();
    test_timed_ec_bounds_blocked_calls();
    test_set_auto_bypasses_unresponsive_latch();
    test_control_latches_ec_timeout_without_hanging();
    test_timed_sensors_bounds_hung_msr_or_nvml_call();
    test_timed_sensors_forward_gpu_readings();
    test_sensor_timeout_latch_blocks_later_reloads();
    test_unknown_gpu_utilization_is_not_treated_as_idle();
    test_control_latches_hung_sensor_without_hanging();
    test_fan_assist_raises_auxiliary_fan_only();
    test_display_worker_is_visible_only();
    test_display_configure_ignores_non_display_changes();
    test_engine_rejects_hot_update_after_fault_latch();
    test_timed_ec_turns_exceptions_into_failed_replies();
    test_safety_temperature_bypasses_max_speed();

    std::printf("\n%s (%d failure%s)\n", g_failures == 0 ? "PASS" : "FAIL", g_failures,
                g_failures == 1 ? "" : "s");
    return g_failures == 0 ? 0 : 1;
}
