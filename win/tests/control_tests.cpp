// Integration tests for Control's scheduling, RPM gating and GPU process-query
// throttle. No hardware or driver is touched: the backends are small fakes.
#include "control.hpp"
#include "cpu_topology.hpp"
#include "display_sensors.hpp"
#include "ec_timeout.hpp"
#include "ec_wmi.hpp"
#include "engine.hpp"
#include "gpu_detect.hpp"
#include "log.hpp"
#include "platform.hpp"
#include "screenshot.hpp"
#include "sensors_timeout.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <tlhelp32.h>
#include <cwchar>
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
    cfc::GpuPresence gpu_presence() const override { return cfc::GpuPresence::Absent; }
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
enum class BlockedChannel { None, Open, CpuTemp, Energy, Metadata, GpuDetect, GpuMeter, GpuClients };

struct TrackedBlockState {
    std::mutex mu;
    std::condition_variable cv;
    BlockedChannel channel = BlockedChannel::None;
    bool entered = false;
    bool release = false;
    std::atomic<bool> alive{true};
    std::atomic<bool> saw_alive_after_release{false};
};

// Backend whose destructor clears `alive`. Each blocking method records whether
// the object was still alive when the blocked call actually returned, which
// deterministically catches a wrapper destroying the backend while a timed-out
// worker is still inside it.
class TrackedBlockingSensors final : public cfc::ISensors {
public:
    explicit TrackedBlockingSensors(std::shared_ptr<TrackedBlockState> state)
        : state_(std::move(state)) {}
    ~TrackedBlockingSensors() override { state_->alive.store(false); }

    bool open(std::string*) override {
        block(BlockedChannel::Open);
        return true;
    }
    std::optional<int> cpu_temp_c() override {
        block(BlockedChannel::CpuTemp);
        return 55;
    }
    std::optional<std::uint64_t> cpu_energy_uj() override {
        block(BlockedChannel::Energy);
        return 1234;
    }
    void detect_gpu() override { block(BlockedChannel::GpuDetect); }
    cfc::GpuPresence gpu_presence() const override { return cfc::GpuPresence::Present; }
    cfc::QueryStatus gpu_meter(cfc::GpuMeter* out) override {
        block(BlockedChannel::GpuMeter);
        if (out)
            *out = {60, 30.0, 20, true};
        return cfc::QueryStatus::Ok;
    }
    cfc::QueryStatus gpu_clients(const std::vector<std::string>&,
                                 cfc::GpuProcList* out) override {
        block(BlockedChannel::GpuClients);
        if (out)
            out->in_use = true;
        return cfc::QueryStatus::Ok;
    }
    std::string cpu_temp_debug() const override {
        const_cast<TrackedBlockingSensors*>(this)->block(BlockedChannel::Metadata);
        return "tracked-debug";
    }
    std::string temp_source_name() const override { return "tracked-sensor"; }

private:
    void block(BlockedChannel channel) {
        if (state_->channel != channel)
            return;
        {
            std::unique_lock lock(state_->mu);
            state_->entered = true;
            state_->cv.notify_all();
            state_->cv.wait(lock, [&] { return state_->release; });
        }
        state_->saw_alive_after_release.store(state_->alive.load(std::memory_order_acquire),
                                               std::memory_order_release);
    }

    std::shared_ptr<TrackedBlockState> state_;
};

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
    cfc::GpuPresence gpu_presence() const override { return presence; }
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
    cfc::GpuPresence presence = cfc::GpuPresence::Present;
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

    cfc::GpuPresence gpu_presence() const override {
        if (gpu_unknown.load())
            return cfc::GpuPresence::Unknown;
        return gpu_is_present.load() ? cfc::GpuPresence::Present : cfc::GpuPresence::Absent;
    }

    cfc::QueryStatus gpu_meter(cfc::GpuMeter* out) override {
        ++gpu_meter_calls;
        if (gpu_meter_timeout.load())
            return cfc::QueryStatus::Timeout;
        if (gpu_meter_fail.load())
            return cfc::QueryStatus::Failed;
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
    std::atomic<bool> gpu_unknown{false};
    std::atomic<int> gpu_temp{50};
    std::atomic<int> gpu_util{0};
    std::atomic<bool> gpu_util_valid{true};
    std::atomic<bool> gpu_clients_in_use{true};
    std::atomic<int> cpu_reads{0};
    std::atomic<int> gpu_client_reads{0};
    std::atomic<int> gpu_meter_calls{0};
    std::atomic<bool> gpu_meter_timeout{false};
    std::atomic<bool> gpu_meter_fail{false};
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
    sensors.gpu_util = 30;
    sensors.gpu_clients_in_use = false;
    cfc::Control control(settings, ec, sensors, &curves);
    std::string err;
    check(control.probe(&err), "probe for stale GPU idle-pause case");
    control.start(true);
    const bool gpu_ready = wait_until(
        [&] {
            const auto s = control.snapshot();
            return s.gpu_mode && s.fans[1].temp == 50;
        },
        1500ms);
    check(gpu_ready && sensors.gpu_meter_calls.load() == 1,
          "stale GPU idle-pause case establishes one real GPU reading first");

    const int calls_after_first = sensors.gpu_meter_calls.load();
    sensors.gpu_meter_timeout = true;
    const bool timed_out_twice = wait_until(
        [&] { return sensors.gpu_meter_calls.load() >= calls_after_first + 2; }, 2500ms);
    std::this_thread::sleep_for(80ms);
    const auto snap = control.snapshot();
    check(timed_out_twice && snap.gpu_mode && snap.fans[1].temp == 50 &&
              !snap.fans[1].conservative_full && sensors.gpu_client_reads.load() == 0 &&
              !ec.is_auto(1),
          "timed-out GPU meter readings keep the last good reading and never enter idle pause or "
          "trigger a process query");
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
    check(timed->open(&err) && timed->gpu_presence() == cfc::GpuPresence::Absent &&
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
// P1 regression: every TimedSensors task (open, metadata/debug, CPU temp,
// energy, GPU detect, GPU meter, GPU clients) must hold a shared reference to
// the backend. Destroying the wrapper after a timeout must not destroy the
// backend until the blocked native call actually returns.
void test_timed_sensors_keep_backend_alive_after_timeout() {
    struct Case {
        BlockedChannel channel;
        const char* name;
        bool open_times_out;
    };
    const Case cases[] = {
        {BlockedChannel::Open, "open", true},
        {BlockedChannel::CpuTemp, "cpu_temp_c", false},
        {BlockedChannel::Energy, "cpu_energy_uj", false},
        {BlockedChannel::Metadata, "open metadata/debug", false},
        {BlockedChannel::GpuDetect, "detect_gpu", false},
        {BlockedChannel::GpuMeter, "gpu_meter", false},
        {BlockedChannel::GpuClients, "gpu_clients", false},
    };
    for (const auto& c : cases) {
        auto state = std::make_shared<TrackedBlockState>();
        state->channel = c.channel;
        auto timed = cfc::make_timed_sensors(
            std::make_unique<TrackedBlockingSensors>(state), std::chrono::milliseconds(70), false);
        std::string err;
        const auto started = Clock::now();
        const bool opened = timed->open(&err);
        if (c.open_times_out) {
            const auto elapsed =
                std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - started);
            check(!opened && elapsed >= std::chrono::milliseconds(50) &&
                      elapsed < std::chrono::milliseconds(700),
                  "timed sensors: blocked open times out at its deadline");
        } else {
            check(opened, "timed sensors: open succeeds around the blocked auxiliary channel");
            if (c.channel == BlockedChannel::GpuDetect)
                check(timed->gpu_presence() == cfc::GpuPresence::Unknown,
                      "timed sensors: GPU detection timeout reports Unknown, not Absent");
            else
                check(timed->gpu_presence() == cfc::GpuPresence::Present,
                      "timed sensors: quick GPU detection forwards Present");
            if (c.channel == BlockedChannel::CpuTemp)
                check(!timed->cpu_temp_c().has_value(), "timed sensors: blocked CPU temp returns nullopt");
            else if (c.channel == BlockedChannel::Energy)
                check(!timed->cpu_energy_uj().has_value(), "timed sensors: blocked energy returns nullopt");
            else if (c.channel == BlockedChannel::GpuMeter) {
                cfc::GpuMeter m{};
                check(timed->gpu_meter(&m) == cfc::QueryStatus::Timeout,
                      "timed sensors: blocked GPU meter returns Timeout");
            } else if (c.channel == BlockedChannel::GpuClients) {
                cfc::GpuProcList p{};
                check(timed->gpu_clients({}, &p) == cfc::QueryStatus::Timeout,
                      "timed sensors: blocked GPU clients returns Timeout");
            }
        }
        bool entered = false;
        {
            std::unique_lock lock(state->mu);
            entered = state->cv.wait_for(lock, 500ms, [&] { return state->entered; });
        }
        check(entered, "timed sensors: backend actually entered the blocked channel");
        const auto destroy_started = Clock::now();
        timed.reset();
        const auto destroy_elapsed =
            std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - destroy_started);
        check(destroy_elapsed < std::chrono::milliseconds(500),
              "timed sensors: destroying the wrapper does not join the blocked worker");
        check(state->alive.load(std::memory_order_acquire),
              "timed sensors: backend object stays alive after wrapper destruction while call is blocked");
        {
            std::lock_guard lock(state->mu);
            state->release = true;
        }
        state->cv.notify_all();
        const bool released = wait_until([&] { return !state->alive.load(std::memory_order_acquire); },
                                         1500ms);
        check(released && state->saw_alive_after_release.load(std::memory_order_acquire),
              "timed sensors: blocked call returns before the backend is destroyed, then it is released");
        (void)c.name;
    }
}

// P2 regression: GPU detection decision table and Unknown fan policy.
// P2 regression: screenshot uses a valid screen DC for GetDIBits, checks every
// GDI return value and releases objects on all error paths.
void test_screenshot_capture_and_failure_paths() {
    const int w = ::GetSystemMetrics(SM_CXVIRTUALSCREEN);
    const int h = ::GetSystemMetrics(SM_CYVIRTUALSCREEN);
    if (w > 0 && h > 0) {
        std::vector<std::uint8_t> dib;
        const bool captured = cfc::capture_screen_dib(&dib);
        BITMAPINFOHEADER hdr{};
        bool header_ok = false;
        if (captured && dib.size() >= sizeof(BITMAPINFOHEADER)) {
            std::memcpy(&hdr, dib.data(), sizeof(BITMAPINFOHEADER));
            header_ok = hdr.biSize == sizeof(BITMAPINFOHEADER) && hdr.biWidth == w &&
                        hdr.biHeight == h && hdr.biPlanes == 1 && hdr.biBitCount == 32 &&
                        hdr.biCompression == BI_RGB &&
                        dib.size() == sizeof(BITMAPINFOHEADER) +
                                           static_cast<std::size_t>(w) *
                                               static_cast<std::size_t>(h) * 4u;
        }
        check(captured && header_ok,
              "screenshot capture succeeds and returns a correctly sized 32-bpp CF_DIB");
    }
    for (int step = 0; step <= 5; ++step) {
        std::vector<std::uint8_t> out(16, 0xAA);
        cfc::set_screenshot_failure_step_for_testing(step);
        const bool captured = cfc::capture_screen_dib(&out);
        cfc::set_screenshot_failure_step_for_testing(-1);
        check(!captured && out.empty(),
              "screenshot GDI creation failure returns false, clears output and cleans up");
    }
    cfc::set_screenshot_failure_step_for_testing(6);
    const bool alloc_failed = cfc::capture_screen_to_clipboard();
    cfc::set_screenshot_failure_step_for_testing(-1);
    check(!alloc_failed, "screenshot GlobalAlloc failure returns false without writing clipboard");
    cfc::set_screenshot_failure_step_for_testing(7);
    const bool clipboard_failed = cfc::capture_screen_to_clipboard();
    cfc::set_screenshot_failure_step_for_testing(-1);
    check(!clipboard_failed, "screenshot OpenClipboard failure returns false and frees the DIB block");
}

void test_gpu_detection_classification() {
    using cfc::GpuPresence;
    using cfc::NvmlProbe;
    check(cfc::classify_gpu_detection(NvmlProbe::Present, false, false, false) ==
              GpuPresence::Present,
          "GPU classification: NVML success is Present");
    check(cfc::classify_gpu_detection(NvmlProbe::Failed, true, true, true) ==
              GpuPresence::Present,
          "GPU classification: nvidia-smi fallback with a name is Present");
    check(cfc::classify_gpu_detection(NvmlProbe::NoLibrary, false, false, false) ==
              GpuPresence::Absent,
          "GPU classification: no nvml.dll and no nvidia-smi is Absent");
    check(cfc::classify_gpu_detection(NvmlProbe::NoDevice, false, false, false) ==
              GpuPresence::Absent,
          "GPU classification: NVML initialized with no device is Absent");
    check(cfc::classify_gpu_detection(NvmlProbe::NoDevice, true, false, false) ==
              GpuPresence::Absent,
          "GPU classification: NVML-confirmed absence is not overturned by a failed nvidia-smi probe");
    check(cfc::classify_gpu_detection(NvmlProbe::Failed, false, false, false) ==
              GpuPresence::Unknown,
          "GPU classification: nvmlInit failure without nvidia-smi is Unknown");
    check(cfc::classify_gpu_detection(NvmlProbe::Failed, true, false, false) ==
              GpuPresence::Unknown,
          "GPU classification: nvmlInit failure plus nvidia-smi timeout is Unknown");
    check(cfc::classify_gpu_detection(NvmlProbe::NoLibrary, true, false, false) ==
              GpuPresence::Unknown,
          "GPU classification: nvml.dll missing while nvidia-smi exists but fails is Unknown");
    check(cfc::classify_gpu_detection(NvmlProbe::Failed, true, true, false) ==
              GpuPresence::Unknown,
          "GPU classification: empty nvidia-smi GPU name is Unknown");
}

// P1 regression: raw NVML return codes (not pre-built NvmlProbe values) must
// map to the right probe/presence result. nvml.h: SUCCESS=0,
// ALREADY_INITIALIZED=5, NOT_FOUND=6 - code 5 must never mean "no device".
void test_nvml_raw_return_code_mapping() {
    using cfc::GpuPresence;
    using cfc::NvmlProbe;
    check(cfc::nvml_rc::kSuccess == 0 && cfc::nvml_rc::kAlreadyInitialized == 5 &&
              cfc::nvml_rc::kNotFound == 6,
          "NVML constants match nvml.h: SUCCESS=0, ALREADY_INITIALIZED=5, NOT_FOUND=6");
    check(cfc::nvml_init_succeeded(0) && !cfc::nvml_init_succeeded(5) &&
              !cfc::nvml_init_succeeded(6) && !cfc::nvml_init_succeeded(9),
          "only raw nvmlInit_v2 code 0 is usable; codes 5, 6 and 9 are not");
    check(cfc::classify_nvml_handle_result(0, true) == NvmlProbe::Present,
          "raw NVML handle code 0 with a valid device handle classifies as Present");
    check(cfc::classify_nvml_handle_result(6, false) == NvmlProbe::NoDevice,
          "raw NVML handle code 6 (NVML_ERROR_NOT_FOUND) classifies as NoDevice");
    check(cfc::classify_nvml_handle_result(5, false) == NvmlProbe::Failed,
          "raw NVML handle code 5 (NVML_ERROR_ALREADY_INITIALIZED) is Failed, never NOT_FOUND");
    check(cfc::classify_nvml_handle_result(0, false) == NvmlProbe::Failed &&
              cfc::classify_nvml_handle_result(3, false) == NvmlProbe::Failed &&
              cfc::classify_nvml_handle_result(9, false) == NvmlProbe::Failed &&
              cfc::classify_nvml_handle_result(999, false) == NvmlProbe::Failed,
          "NVML success without a handle and other NVML error codes classify as Failed");
    check(cfc::classify_gpu_detection(cfc::classify_nvml_handle_result(6, false), false, false,
                                      false) == GpuPresence::Absent,
          "raw NVML code 6 reaches Absent when nvidia-smi is not available");
    check(cfc::classify_gpu_detection(cfc::classify_nvml_handle_result(5, false), false, false,
                                      false) == GpuPresence::Unknown,
          "raw NVML code 5 reaches Unknown (conservative side), never Absent");
    check(cfc::classify_gpu_detection(cfc::classify_nvml_handle_result(0, true), false, false,
                                      false) == GpuPresence::Present,
          "raw NVML handle success reaches Present");
}

// P2 regression: ERROR_MOD_NOT_FOUND from LoadLibraryEx can mean a dependency
// is missing while nvml.dll itself exists. Only a confirmed absent target file
// may become NoLibrary/Absent; present or inconclusive checks stay Unknown.
// nvmlShutdown is part of the required export contract.
void test_nvml_load_failure_and_required_exports() {
    using cfc::GpuPresence;
    using cfc::NvmlProbe;
    check(cfc::classify_nvml_load_failure(true, true) == NvmlProbe::Failed,
          "nvml.dll present in System32 + load failure is Failed, not NoLibrary");
    check(cfc::classify_gpu_detection(cfc::classify_nvml_load_failure(true, true), false, false,
                                      false) == GpuPresence::Unknown,
          "present nvml.dll with a missing dependency stays Unknown (never CPU-only)");
    check(cfc::classify_nvml_load_failure(false, true) == NvmlProbe::NoLibrary &&
              cfc::classify_gpu_detection(NvmlProbe::NoLibrary, false, false, false) ==
                  GpuPresence::Absent,
          "only a confirmed absent nvml.dll without nvidia-smi becomes NoLibrary/Absent");
    check(cfc::classify_nvml_load_failure(false, false) == NvmlProbe::Failed &&
              cfc::classify_gpu_detection(cfc::classify_nvml_load_failure(false, false), false,
                                          false, false) == GpuPresence::Unknown,
          "inconclusive nvml.dll file check stays Failed/Unknown, not CPU-only");
    check(cfc::nvml_required_exports_present(true, true, true, true, true, true),
          "all required NVML exports (including nvmlShutdown) pass");
    check(!cfc::nvml_required_exports_present(true, false, true, true, true, true),
          "missing nvmlShutdown rejects NVML initialization");
    check(!cfc::nvml_required_exports_present(false, true, true, true, true, true) &&
              !cfc::nvml_required_exports_present(true, true, false, true, true, true) &&
              !cfc::nvml_required_exports_present(true, true, true, false, true, true) &&
              !cfc::nvml_required_exports_present(true, true, true, true, false, true) &&
              !cfc::nvml_required_exports_present(true, true, true, true, true, false),
          "every required NVML export is enforced");
}

// P1 regression: fan 2 GPU state matrix, verified through the real EC fan
// commands (and fan 1 unchanged) rather than only a snapshot boolean.

// Absent + failed/unread meter: unchanged CPU-only curve, no guard, no fault.
void test_gpu_state_matrix_absent_stays_cpu_only() {
    const auto cfg = make_config(200);
    cfc::Config limited = cfg;
    limited.cpu.max_speed = 100;
    limited.gpu.max_speed = 100;
    limited.gpu_cpu_only.max_speed = 60;
    auto curves = cfc::default_curves();
    curves.interval_sec = 1;
    curves.rate_limit = false;
    curves.show_rpm = false;
    curves.show_power = false;
    curves.cpu.points = {{0, 35}, {100, 35}};
    curves.gpu.points = {{0, 80}, {100, 80}};

    FakeEc ec;
    FakeSensors sensors;
    sensors.gpu_is_present = false; // explicit Absent
    sensors.gpu_meter_fail = true;  // would fail if it were ever queried
    sensors.cpu_temp = 45;
    cfc::Control control(limited, ec, sensors, &curves);
    std::string err;
    check(control.probe(&err), "probe for absent-GPU matrix case");
    control.start(true);
    const bool cpu_only = wait_until(
        [&] {
            const auto s = control.snapshot();
            return s.gpu_presence == cfc::GpuPresence::Absent && !s.gpu_mode &&
                   !s.fans[1].conservative_full && s.fans[1].temp == 45;
        },
        1500ms);
    const bool speeds = ec.wait_for_speed(1, 35, 1500ms) && ec.wait_for_speed(2, 35, 1500ms);
    check(cpu_only && speeds,
          "absent GPU keeps fan 2 on the CPU-only curve (35%), not the GPU curve (80%) or the 100% guard");
    std::this_thread::sleep_for(1150ms);
    const auto snap = control.snapshot();
    check(sensors.gpu_meter_calls.load() == 0 && !snap.gpu_temp_fault && !snap.cpu_temp_fault &&
              ec.speed(1) == 35 && ec.speed(2) == 35,
          "absent GPU never queries the GPU meter, never enters the guard and never faults");
    control.stop();
}

// Present + first read fails: fan 2 enters the conservative 100% guard (not
// CPU-only), fan 1 is untouched, and sustained failure still hands both fans
// back to EC auto through the existing 3-strike limit.
void test_gpu_state_matrix_present_first_read_failure_guards_then_halts() {
    const auto cfg = make_config(200);
    cfc::Config limited = cfg;
    limited.gpu.max_speed = 50;
    limited.gpu_cpu_only.max_speed = 50;
    auto curves = cfc::default_curves();
    curves.interval_sec = 1;
    curves.rate_limit = true; // the guard must bypass slew limiting too
    curves.show_rpm = false;
    curves.show_power = false;
    curves.cpu.points = {{0, 20}, {100, 20}};
    curves.gpu.points = {{0, 30}, {100, 30}};

    FakeEc ec;
    FakeSensors sensors;
    sensors.gpu_is_present = true; // GPU confirmed Present
    sensors.gpu_meter_fail = true; // but the very first temperature read fails
    sensors.cpu_temp = 45;
    cfc::Control control(limited, ec, sensors, &curves);
    std::string err;
    check(control.probe(&err), "probe for Present GPU first-read-failure matrix case");
    control.start(true);

    const bool guarded = wait_until(
        [&] {
            const auto s = control.snapshot();
            return s.gpu_presence == cfc::GpuPresence::Present && !s.gpu_mode &&
                   s.fans[1].conservative_full;
        },
        1500ms);
    const auto guarded_snap = control.snapshot();
    check(guarded && guarded_snap.fans[1].curve_target == 100 &&
              guarded_snap.fans[0].curve_target == 20 && guarded_snap.fans[1].temp == 0,
          "Present GPU with a failed first read marks the conservative guard on fan 2 only");
    check(ec.wait_for_speed(2, 100, 1500ms),
          "Present-GPU guard forces fan 2 to 100% despite the 30% curve and 50% max_speed");
    const bool fan1_ok = ec.wait_for_speed(1, 20, 1500ms);
    const auto fan1_hist = ec.history(1);
    check(fan1_ok && !fan1_hist.empty() &&
              std::all_of(fan1_hist.begin(), fan1_hist.end(), [](int v) { return v == 20; }),
          "Present-GPU guard leaves fan 1 on its normal CPU curve (20% only)");

    const bool halted = wait_until(
        [&] {
            return control.snapshot().gpu_temp_fault && ec.is_auto(1) && ec.is_auto(2) &&
                   ec.auto_calls(1) >= 1 && ec.auto_calls(2) >= 1;
        },
        4500ms);
    check(halted && sensors.gpu_meter_calls.load() >= 3,
          "Present-GPU guard keeps the 3-strike limit: sustained failure halts and returns both fans to EC auto");
    const auto fan1_after = ec.history(1);
    check(std::all_of(fan1_after.begin(), fan1_after.end(), [](int v) { return v == 20; }),
          "fan 1 never receives a guard or fault duty on the Present-GPU path");
    control.stop();
}

// P1 regression: a full reload seeds the old Snapshot for display/duty
// continuity, but the old GPU temperature must not count as a reading in the
// new Control lifecycle. If the first post-reload GPU read fails, fan 2 must
// enter the 100% conservative guard instead of following the GPU curve with
// the stale 45 C value, and then recover onto the real GPU curve.
void test_reload_seeded_gpu_cache_does_not_bypass_guard() {
    const auto cfg = make_config(200);
    cfc::Config limited = cfg;
    limited.cpu.max_speed = 100;
    limited.gpu.max_speed = 50;
    limited.gpu_cpu_only.max_speed = 50;
    auto curves = cfc::default_curves();
    curves.interval_sec = 1;
    curves.rate_limit = false;
    curves.show_rpm = false;
    curves.show_power = false;
    curves.cpu.points = {{0, 20}, {100, 20}};
    curves.gpu.points = {{0, 30}, {100, 30}};

    cfc::Snapshot previous{};
    previous.gpu_mode = true;
    previous.gpu_presence = cfc::GpuPresence::Present;
    previous.fans[0].temp = 45;
    previous.fans[1].temp = 45;
    previous.fans[0].speed = 20;
    previous.fans[1].speed = 20;

    FakeEc ec;
    FakeSensors sensors;
    sensors.gpu_is_present = true;
    sensors.gpu_meter_fail = true; // first GPU read in the new lifecycle fails
    sensors.cpu_temp = 45;
    cfc::Control control(limited, ec, sensors, &curves);
    std::string err;
    check(control.probe(&err), "probe for reloaded GPU cache guard case");
    control.seed_snapshot(previous);
    const auto seeded = control.snapshot();
    check(seeded.gpu_mode && seeded.fans[1].temp == 45,
          "full reload keeps old GPU mode/temperature in the initial display snapshot");
    control.start(true);

    const bool guarded = wait_until(
        [&] {
            const auto s = control.snapshot();
            return s.gpu_presence == cfc::GpuPresence::Present && !s.gpu_mode &&
                   s.fans[1].conservative_full && s.fans[1].temp == 0;
        },
        1500ms);
    check(guarded && control.snapshot().fans[1].curve_target == 100,
          "seeded GPU cache is display-only: failed first read still marks the 100% guard");
    check(ec.wait_for_speed(2, 100, 1500ms),
          "failed first GPU read after reload forces fan 2 to 100% despite old cache and 50% cap");
    check(ec.wait_for_speed(1, 20, 1500ms) && ec.speed(1) == 20,
          "reloaded GPU guard leaves fan 1 on its CPU curve");
    check(ec.history(2) == std::vector<int>({20, 100}),
          "fan 2 never receives the stale GPU curve duty (30%) after reload");

    sensors.gpu_temp = 70;
    sensors.gpu_util = 30;
    sensors.gpu_meter_fail = false;
    const bool recovered = wait_until(
        [&] {
            const auto s = control.snapshot();
            return s.gpu_mode && s.fans[1].temp == 70 && !s.fans[1].conservative_full;
        },
        2500ms);
    check(recovered && ec.wait_for_speed(2, 30, 1500ms),
          "a real GPU reading after reload releases the guard and uses the GPU curve");
    check(ec.speed(1) == 20, "fan 1 stays on its CPU curve while the reloaded GPU path recovers");
    control.stop();
}

// P1/P2 regression: probe() already read the current CPU temperature (85 C)
// before seed_snapshot(). The old Snapshot (45 C) may stay for initial UI
// display, but the first formal sample failure must keep using the fresh 85 C
// probe reading rather than the stale snapshot value.
void test_reload_seeded_cpu_cache_keeps_probe_reading() {
    const auto cfg = make_config(200);
    auto curves = cfc::default_curves();
    curves.interval_sec = 1;
    curves.rate_limit = false;
    curves.show_rpm = false;
    curves.show_power = false;
    curves.cpu.points = {{0, 30}, {45, 30}, {85, 70}, {100, 90}};
    curves.gpu.points = {{0, 20}, {100, 20}};

    cfc::Snapshot previous{};
    previous.gpu_mode = false;
    previous.gpu_presence = cfc::GpuPresence::Absent;
    previous.fans[0].temp = 45;
    previous.fans[1].temp = 45;
    previous.fans[0].speed = 20;
    previous.fans[1].speed = 20;

    FakeEc ec;
    FakeSensors sensors;
    sensors.gpu_is_present = false;
    sensors.cpu_temp = 85;
    cfc::Control control(cfg, ec, sensors, &curves);
    std::string err;
    check(control.probe(&err), "probe reads 85 C for the reloaded CPU cache case");
    control.seed_snapshot(previous);
    sensors.cpu_temp_fail = true; // first formal sample fails
    control.start(true);

    const bool kept_probe = wait_until(
        [&] {
            const auto s = control.snapshot();
            return s.fans[0].temp == 85 && !s.cpu_temp_fault;
        },
        1200ms);
    const auto snap = control.snapshot();
    check(kept_probe && snap.fans[0].curve_target == 70 && snap.fans[1].temp == 85,
          "seeded CPU cache does not overwrite probe's 85 C control baseline");
    check(ec.wait_for_speed(1, 70, 1200ms),
          "fan 1 follows the curve for probe's 85 C, not the stale 45 C snapshot");
    check(ec.history(1) == std::vector<int>({20, 70}),
          "fan 1 never receives the stale 45 C curve target (30%)");
    control.stop();
}

// Present + first read fails, then the meter recovers: the guard releases and
// fan 2 follows the real GPU curve again with no leftover fault/guard state.
void test_gpu_state_matrix_present_first_read_failure_recovers() {
    const auto cfg = make_config(200);
    auto curves = cfc::default_curves();
    curves.interval_sec = 1;
    curves.rate_limit = false;
    curves.show_rpm = false;
    curves.show_power = false;
    curves.cpu.points = {{0, 25}, {100, 25}};
    curves.gpu.points = {{0, 45}, {100, 45}};

    FakeEc ec;
    FakeSensors sensors;
    sensors.gpu_is_present = true;
    sensors.gpu_meter_fail = true;
    sensors.cpu_temp = 45;
    cfc::Control control(cfg, ec, sensors, &curves);
    std::string err;
    check(control.probe(&err), "probe for Present GPU guard recovery case");
    control.start(true);
    const bool guarded = wait_until(
        [&] {
            const auto s = control.snapshot();
            return s.gpu_presence == cfc::GpuPresence::Present && !s.gpu_mode &&
                   s.fans[1].conservative_full;
        },
        1500ms);
    check(guarded && ec.wait_for_speed(2, 100, 1500ms) && ec.wait_for_speed(1, 25, 1500ms),
          "Present GPU with a failed first read starts in the 100% guard while fan 1 follows the CPU curve");

    // The GPU driver answers again: fan 2 must leave the guard and follow the
    // real GPU curve, without any leftover fault or guard state.
    sensors.gpu_temp = 70;
    sensors.gpu_util = 30;
    sensors.gpu_meter_fail = false;
    const bool recovered = wait_until(
        [&] {
            const auto s = control.snapshot();
            return s.gpu_mode && s.fans[1].temp == 70 && !s.fans[1].conservative_full &&
                   s.fans[1].curve == &curves.gpu && !s.gpu_temp_fault;
        },
        2500ms);
    check(recovered && ec.wait_for_speed(2, 45, 1500ms),
          "a successful reading releases the guard and restores the GPU curve for fan 2 (45%)");
    std::this_thread::sleep_for(1150ms);
    const auto snap = control.snapshot();
    check(snap.gpu_mode && !snap.fans[1].conservative_full && !snap.gpu_temp_fault &&
              ec.speed(1) == 25 && ec.speed(2) == 45,
          "after recovery no guard or fault state lingers and fan 1 stays on its CPU curve");
    const auto fan1_hist = ec.history(1);
    check(fan1_hist == std::vector<int>({20, 25}),
          "fan 1 is never disturbed by the guard or its release (history 20 -> 25 only)");
    control.stop();
}

// Present + a successful reading, then failures: the cached reading stays in
// control through the grace window (GPU curve, no CPU-only fallback and no
// 100% guard), then the 3-strike limit returns both fans to EC auto.
void test_gpu_state_matrix_present_cache_then_failure_hands_back_to_ec() {
    const auto cfg = make_config(200);
    auto curves = cfc::default_curves();
    curves.interval_sec = 1;
    curves.rate_limit = false;
    curves.show_rpm = false;
    curves.show_power = false;
    curves.cpu.points = {{0, 25}, {100, 25}};
    curves.gpu.points = {{0, 45}, {100, 45}};

    FakeEc ec;
    FakeSensors sensors;
    sensors.gpu_is_present = true;
    sensors.gpu_temp = 70;
    sensors.gpu_util = 30;
    sensors.cpu_temp = 45;
    cfc::Control control(cfg, ec, sensors, &curves);
    std::string err;
    check(control.probe(&err), "probe for Present GPU cached-then-failing case");
    control.start(true);
    const bool gpu_mode = wait_until(
        [&] {
            const auto s = control.snapshot();
            return s.gpu_presence == cfc::GpuPresence::Present && s.gpu_mode &&
                   s.fans[1].temp == 70 && !s.fans[1].conservative_full;
        },
        1500ms);
    check(gpu_mode && ec.wait_for_speed(1, 25, 1500ms) && ec.wait_for_speed(2, 45, 1500ms),
          "Present GPU with a working meter uses the GPU curve (45%) and keeps fan 1 on 25%");

    sensors.gpu_meter_fail = true;
    const bool two_failures =
        wait_until([&] { return sensors.gpu_meter_calls.load() >= 3; }, 2600ms);
    std::this_thread::sleep_for(80ms);
    const auto grace = control.snapshot();
    check(two_failures && grace.gpu_mode && grace.fans[1].temp == 70 &&
              !grace.fans[1].conservative_full && !grace.gpu_temp_fault &&
              ec.speed(1) == 25 && ec.speed(2) == 45,
          "two failed samples keep the cached GPU reading in control: fan 2 stays on the GPU curve, no guard or CPU-only fallback");
    const bool halted = wait_until(
        [&] {
            return control.snapshot().gpu_temp_fault && ec.is_auto(1) && ec.is_auto(2) &&
                   ec.auto_calls(1) >= 1 && ec.auto_calls(2) >= 1;
        },
        3000ms);
    check(halted && ec.speed(1) == 25 && ec.speed(2) == 45,
          "third consecutive GPU meter failure halts software control and returns both fans to EC auto");
    check(ec.history(2) == std::vector<int>({20, 45}),
          "fan 2 never saw a 100% guard or CPU-only duty before the EC hand-back (history 20 -> 45)");
    control.stop();
}

// Present + readable from the start: normal GPU curve behavior, fan 1 unchanged.
void test_gpu_state_matrix_present_readable_uses_gpu_curve() {
    const auto cfg = make_config(200);
    auto curves = cfc::default_curves();
    curves.interval_sec = 1;
    curves.rate_limit = false;
    curves.show_rpm = false;
    curves.show_power = false;
    curves.cpu.points = {{0, 25}, {100, 25}};
    curves.gpu.points = {{0, 45}, {100, 45}};

    FakeEc ec;
    FakeSensors sensors;
    sensors.gpu_is_present = true;
    sensors.gpu_temp = 70;
    sensors.gpu_util = 30;
    sensors.cpu_temp = 45;
    cfc::Control control(cfg, ec, sensors, &curves);
    std::string err;
    check(control.probe(&err), "probe for Present GPU readable matrix case");
    control.start(true);
    const bool gpu_mode = wait_until(
        [&] {
            const auto s = control.snapshot();
            return s.gpu_presence == cfc::GpuPresence::Present && s.gpu_mode &&
                   s.fans[1].temp == 70 && !s.fans[1].conservative_full &&
                   s.fans[1].curve == &curves.gpu;
        },
        1500ms);
    check(gpu_mode && ec.wait_for_speed(1, 25, 1500ms) && ec.wait_for_speed(2, 45, 1500ms),
          "Present GPU with a working meter uses the GPU curve for fan 2 (45%) and keeps fan 1 on its CPU curve (25%)");
    control.stop();
}

void test_timed_sensors_forward_unknown_gpu_presence() {
    auto sensors = std::make_unique<OkSensors>();
    sensors->presence = cfc::GpuPresence::Unknown;
    auto timed = cfc::make_timed_sensors(std::move(sensors), std::chrono::milliseconds(300), false);
    std::string err;
    check(timed->open(&err) && timed->gpu_presence() == cfc::GpuPresence::Unknown,
          "timed sensors forward an Unknown GPU presence instead of collapsing it to false");
}

void test_gpu_unknown_uses_conservative_guard_then_halts() {
    const auto cfg = make_config(200);
    cfc::Config limited = cfg;
    limited.gpu.max_speed = 50;
    limited.gpu_cpu_only.max_speed = 50;
    auto curves = cfc::default_curves();
    curves.interval_sec = 1;
    curves.rate_limit = true; // guard must bypass slew limiting too
    curves.show_rpm = false;
    curves.show_power = false;
    curves.cpu.points = {{0, 20}, {100, 20}};
    curves.gpu.points = {{0, 30}, {100, 30}};

    FakeEc ec;
    FakeSensors sensors;
    sensors.gpu_unknown = true;
    sensors.gpu_meter_fail = true;
    sensors.cpu_temp = 45;
    cfc::Control control(limited, ec, sensors, &curves);
    std::string err;
    check(control.probe(&err), "probe for unknown-GPU conservative guard case");
    control.start(true);

    const bool guarded = wait_until(
        [&] {
            const auto s = control.snapshot();
            return s.gpu_presence == cfc::GpuPresence::Unknown && !s.gpu_mode &&
                   s.fans[1].conservative_full;
        },
        1500ms);
    const auto guarded_snap = control.snapshot();
    check(guarded && guarded_snap.fans[1].curve_target == 100 &&
              guarded_snap.fans[0].curve_target == 20,
          "unknown GPU without readings marks the conservative guard on fan 2 only");
    check(ec.wait_for_speed(2, 100, 1500ms),
          "unknown-GPU guard forces fan 2 to 100% despite 30% curve and 50% max_speed");
    check(ec.speed(1) == 20, "unknown-GPU guard leaves fan 1 on its normal CPU curve");

    // Sustained failure still hands both fans back to EC auto via the existing
    // 3-strike fault latch (safe hardware fallback), instead of the CPU-only curve.
    const bool halted = wait_until(
        [&] {
            return control.snapshot().gpu_temp_fault && ec.auto_calls(1) >= 1 &&
                   ec.auto_calls(2) >= 1;
        },
        4500ms);
    check(halted, "sustained unreadable unknown GPU halts software control and restores both fans to EC auto");
    control.stop();
}

void test_gpu_unknown_but_readable_uses_gpu_curve() {
    const auto cfg = make_config(200);
    auto curves = cfc::default_curves();
    curves.interval_sec = 1;
    curves.rate_limit = false;
    curves.show_rpm = false;
    curves.show_power = false;
    curves.cpu.points = {{0, 25}, {100, 25}};
    curves.gpu.points = {{0, 45}, {100, 45}};

    FakeEc ec;
    FakeSensors sensors;
    sensors.gpu_unknown = true;
    sensors.cpu_temp = 45;
    sensors.gpu_temp = 70;
    sensors.gpu_util = 30;
    cfc::Control control(cfg, ec, sensors, &curves);
    std::string err;
    check(control.probe(&err), "probe for unknown-GPU but readable case");
    control.start(true);
    const bool gpu_mode = wait_until(
        [&] {
            const auto s = control.snapshot();
            return s.gpu_mode && s.fans[1].temp == 70 && !s.fans[1].conservative_full;
        },
        1500ms);
    check(gpu_mode && ec.wait_for_speed(2, 45, 1500ms),
          "unknown detection that still yields readings switches fan 2 to the real GPU curve");
    const auto snap = control.snapshot();
    check(snap.gpu_presence == cfc::GpuPresence::Unknown && !snap.gpu_temp_fault,
          "snapshot keeps the detection result Unknown and reports no GPU fault while readings work");
    control.stop();
}

void test_timed_sensors_forward_gpu_readings() {
    auto timed = cfc::make_timed_sensors(std::make_unique<OkSensors>(),
                                         std::chrono::milliseconds(500), false);
    std::string err;
    check(timed->open(&err) && timed->gpu_presence() == cfc::GpuPresence::Present &&
              timed->cpu_temp_c() == 52,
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
    cfc::GpuPresence gpu_presence() const override { return cfc::GpuPresence::Absent; }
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

void test_cpu_topology_cache_helper() {
    const auto fake = cfc::query_cpu_group_counts(
        [] { return static_cast<WORD>(3); },
        [](WORD g) -> DWORD { return g == 0 ? 64u : g == 1 ? 300u : 5u; });
    check(fake.size() == 3 && fake[0] == 64 && fake[1] == 64 && fake[2] == 5,
          "CPU topology helper records every group and caps each group at 64 CPUs");
    const auto none = cfc::query_cpu_group_counts([] { return static_cast<WORD>(0); },
                                                  [](WORD) -> DWORD { return 64u; });
    check(none.empty(), "CPU topology helper handles zero active processor groups");
    const WORD real_groups = ::GetActiveProcessorGroupCount();
    const auto real = cfc::query_cpu_group_counts(
        [] { return ::GetActiveProcessorGroupCount(); },
        [](WORD g) { return ::GetActiveProcessorCount(g); });
    bool real_ok = real.size() == real_groups && !real.empty();
    for (DWORD count : real) {
        if (count == 0 || count > 64)
            real_ok = false;
    }
    check(real_ok, "CPU topology helper matches the host's active processor groups");
}

void test_process_capture_helper() {
    wchar_t sys[MAX_PATH]{};
    const UINT n = ::GetSystemDirectoryW(sys, MAX_PATH);
    const std::wstring sysdir = n ? std::wstring(sys, n) : std::wstring();
    const std::wstring cmd_exe = sysdir + L"\\cmd.exe";
    const std::wstring ping_exe = sysdir + L"\\ping.exe";
    check(::GetFileAttributesW(cmd_exe.c_str()) != INVALID_FILE_ATTRIBUTES &&
              ::GetFileAttributesW(ping_exe.c_str()) != INVALID_FILE_ATTRIBUTES,
          "process capture test helpers cmd.exe and ping.exe exist");

    std::string out;
    const std::wstring big_cmd =
        L"\"" + cmd_exe +
        L"\" /d /s /c \"for /l %i in (1,1,4000) do @echo 0123456789abcdef0123456789abcdef0123456789\"";
    auto t0 = std::chrono::steady_clock::now();
    auto st = cfc::run_process_capture(big_cmd, 5000ms, &out);
    const auto big_ms =
        std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0)
            .count();
    const auto newlines = std::count(out.begin(), out.end(), '\n');
    check(st == cfc::ProcessStatus::Ok && out.size() > 150 * 1024 &&
              out.size() < 1024 * 1024 && newlines >= 3900 && big_ms < 4000,
          "process capture drains a large output stream while the child runs (no pipe deadlock)");

    const std::wstring overflow_cmd =
        L"\"" + cmd_exe +
        L"\" /d /s /c \"for /l %i in (1,1,30000) do @echo 0123456789abcdef0123456789abcdef0123456789\"";
    out.assign("stale");
    t0 = std::chrono::steady_clock::now();
    st = cfc::run_process_capture(overflow_cmd, 6000ms, &out);
    const auto overflow_ms =
        std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0)
            .count();
    check(st == cfc::ProcessStatus::Failed && out.size() <= 1024 * 1024 &&
              out.find("stale") == std::string::npos && overflow_ms < 3000,
          "process capture stops a child whose output exceeds the 1 MiB cap");

    const std::wstring timeout_cmd = L"\"" + ping_exe + L"\" -n 20 127.0.0.1";
    out.assign("stale");
    t0 = std::chrono::steady_clock::now();
    st = cfc::run_process_capture(timeout_cmd, 400ms, &out);
    const auto timeout_ms =
        std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0)
            .count();
    check(st == cfc::ProcessStatus::Timeout && timeout_ms >= 250 && timeout_ms < 900 &&
              out.find("stale") == std::string::npos,
          "process capture timeout terminates and reaps the child inside the timeout budget");

    out.assign("stale");
    st = cfc::run_process_capture(L"\"" + cmd_exe + L"\" /d /s /c \"exit /b 7\"", 3000ms, &out);
    check(st == cfc::ProcessStatus::Failed && out.empty(),
          "process capture reports a non-zero exit as Failed and clears output");

    out.assign("stale");
    st = cfc::run_process_capture(L"\"" + cmd_exe + L"\" /d /s /c \"exit /b 0\"", 3000ms, &out);
    check(st == cfc::ProcessStatus::Ok && out.empty(),
          "process capture accepts a silent success with empty output");

    st = cfc::run_process_capture(
        L"\"" + cmd_exe + L"\" /d /s /c \"echo out-marker&&echo err-marker 1>&2\"", 3000ms, &out);
    check(st == cfc::ProcessStatus::Ok && out.find("out-marker") != std::string::npos &&
              out.find("err-marker") != std::string::npos,
          "process capture merges stdout and stderr into one stream");
}

namespace {

bool process_name_running(const std::wstring& exe_name) {
    HANDLE snap = ::CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snap == INVALID_HANDLE_VALUE)
        return false;
    PROCESSENTRY32W entry{};
    entry.dwSize = sizeof(entry);
    bool found = false;
    if (::Process32FirstW(snap, &entry)) {
        do {
            if (_wcsicmp(entry.szExeFile, exe_name.c_str()) == 0) {
                found = true;
                break;
            }
        } while (::Process32NextW(snap, &entry));
    }
    ::CloseHandle(snap);
    return found;
}

std::atomic<int> g_wait_fail_first_calls{0};

DWORD WINAPI wait_fail_first_call(HANDLE process, DWORD ms) {
    if (g_wait_fail_first_calls.fetch_add(1) == 0) {
        ::SetLastError(ERROR_INVALID_HANDLE);
        return WAIT_FAILED;
    }
    return ::WaitForSingleObject(process, ms);
}

BOOL WINAPI terminate_fail_hook(HANDLE, UINT) {
    ::SetLastError(ERROR_ACCESS_DENIED);
    return FALSE;
}

DWORD WINAPI wait_fail_hook(HANDLE, DWORD) {
    ::SetLastError(ERROR_INVALID_HANDLE);
    return WAIT_FAILED;
}

BOOL WINAPI exit_code_fail_hook(HANDLE, LPDWORD) {
    ::SetLastError(ERROR_INVALID_HANDLE);
    return FALSE;
}

std::atomic<int> g_peek_fail_calls{0};

BOOL WINAPI peek_access_denied_hook(HANDLE, LPVOID, DWORD, LPDWORD, LPDWORD, LPDWORD) {
    g_peek_fail_calls.fetch_add(1);
    ::SetLastError(ERROR_ACCESS_DENIED);
    return FALSE;
}

BOOL WINAPI peek_broken_pipe_hook(HANDLE, LPVOID, DWORD, LPDWORD, LPDWORD, LPDWORD) {
    ::SetLastError(ERROR_BROKEN_PIPE);
    return FALSE;
}

std::atomic<int> g_read_fail_calls{0};

BOOL WINAPI read_access_denied_hook(HANDLE, LPVOID, DWORD, LPDWORD, LPOVERLAPPED) {
    g_read_fail_calls.fetch_add(1);
    ::SetLastError(ERROR_ACCESS_DENIED);
    return FALSE;
}

BOOL WINAPI read_broken_pipe_hook(HANDLE handle, LPVOID buffer, DWORD want, LPDWORD got,
                                  LPOVERLAPPED overlapped) {
    g_read_fail_calls.fetch_add(1);
    if (g_read_fail_calls.load() == 1) {
        ::SetLastError(ERROR_BROKEN_PIPE);
        return FALSE;
    }
    return ::ReadFile(handle, buffer, want, got, overlapped);
}

BOOL WINAPI read_zero_bytes_hook(HANDLE handle, LPVOID buffer, DWORD want, LPDWORD got,
                                 LPOVERLAPPED overlapped) {
    g_read_fail_calls.fetch_add(1);
    if (g_read_fail_calls.load() == 1) {
        if (got)
            *got = 0;
        ::SetLastError(ERROR_SUCCESS);
        return TRUE;
    }
    return ::ReadFile(handle, buffer, want, got, overlapped);
}

HANDLE g_inherit_probe_read = nullptr;
HANDLE g_inherit_probe_write = nullptr;
bool g_inherit_probe_called = false;
DWORD g_inherit_probe_error = 0;

void inherit_scope_probe_created(HANDLE) {
    // The child already exists (suspended) and has inherited its handles.
    // Close the parent's copy of an unrelated inheritable pipe write end: if
    // the child also inherited it, the pipe stays open; if inheritance was
    // restricted to stdin/stdout, PeekNamedPipe reports ERROR_BROKEN_PIPE.
    if (g_inherit_probe_write) {
        ::CloseHandle(g_inherit_probe_write);
        g_inherit_probe_write = nullptr;
    }
    DWORD available = 0;
    g_inherit_probe_called = true;
    g_inherit_probe_error =
        ::PeekNamedPipe(g_inherit_probe_read, nullptr, 0, nullptr, &available, nullptr)
            ? 0
            : ::GetLastError();
}

} // namespace

// P3 regression: run_process_capture() must check TerminateProcess() and
// WaitForSingleObject() results, confirm exit (WAIT_OBJECT_0) before reading
// the exit code, and report an explicit ReapFailed error when the exit cannot
// be confirmed. Win32 failures are injected through ProcessCaptureHooks.
void test_process_capture_reap_confirmation_and_fault_injection() {
    wchar_t sys[MAX_PATH]{};
    const UINT n = ::GetSystemDirectoryW(sys, MAX_PATH);
    const std::wstring sysdir = n ? std::wstring(sys, n) : std::wstring();
    const std::wstring ping_exe = sysdir + L"\\ping.exe";
    const std::wstring cmd_exe = sysdir + L"\\cmd.exe";

    // Unique copies let the test verify child exit through the system process
    // list without colliding with other ping/cmd instances on the machine.
    const auto dir = std::filesystem::temp_directory_path() / "cfc_control_tests" / "proc_capture";
    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
    std::filesystem::create_directories(dir, ec);
    const std::wstring tag = std::to_wstring(::GetCurrentProcessId());
    const std::wstring ping_name = L"cfc_capture_ping_" + tag + L".exe";
    const std::wstring cmd_name = L"cfc_capture_cmd_" + tag + L".exe";
    const auto ping_copy = dir / ping_name;
    const auto cmd_copy = dir / cmd_name;
    std::filesystem::copy_file(ping_exe, ping_copy, std::filesystem::copy_options::overwrite_existing,
                               ec);
    std::filesystem::copy_file(cmd_exe, cmd_copy, std::filesystem::copy_options::overwrite_existing,
                               ec);
    check(std::filesystem::exists(ping_copy) && std::filesystem::exists(cmd_copy),
          "process capture test copies ping.exe and cmd.exe to unique helper names");

    const auto wait_gone = [](const std::wstring& name, int ms) {
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(ms);
        while (process_name_running(name)) {
            if (std::chrono::steady_clock::now() >= deadline)
                return false;
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
        }
        return true;
    };
    const std::wstring ping_long = L"\"" + ping_copy.wstring() + L"\" -n 20 127.0.0.1";
    const std::wstring overflow_cmd =
        L"\"" + cmd_copy.wstring() +
        L"\" /d /s /c \"for /l %i in (1,1,30000) do @echo 0123456789abcdef0123456789abcdef0123456789\"";
    const std::wstring exit0_cmd = L"\"" + cmd_copy.wstring() + L"\" /d /s /c \"exit /b 0\"";

    // 1. Normal timeout: the child is confirmed gone when Timeout is returned.
    std::string out;
    auto t0 = std::chrono::steady_clock::now();
    auto st = cfc::run_process_capture(ping_long, 350ms, &out);
    const auto timeout_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                                std::chrono::steady_clock::now() - t0)
                                .count();
    check(st == cfc::ProcessStatus::Timeout && timeout_ms >= 250 && timeout_ms < 1200,
          "process capture timeout returns Timeout inside the budget");
    check(wait_gone(ping_name, 500),
          "process capture timeout child is already gone when Timeout is returned (exit confirmed)");

    // 2. Output overflow: same exit confirmation on the capture-cap path.
    out.assign("stale");
    t0 = std::chrono::steady_clock::now();
    st = cfc::run_process_capture(overflow_cmd, 6000ms, &out);
    const auto overflow_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                                 std::chrono::steady_clock::now() - t0)
                                 .count();
    check(st == cfc::ProcessStatus::Failed && out.size() <= 1024 * 1024 &&
              out.find("stale") == std::string::npos && overflow_ms < 3000,
          "process capture output overflow still returns Failed within the budget");
    check(wait_gone(cmd_name, 500),
          "process capture output-overflow child is confirmed gone before Failed is returned");

    const cfc::ProcessCaptureHooks real_hooks{};

    // 3. TerminateProcess fails and a long-running child stays alive past the
    // grace window: must be ReapFailed, never a normal Timeout, and the
    // kill-on-close job must terminate it even though TerminateProcess failed.
    cfc::ProcessCaptureHooks hooks{};
    hooks.terminate_process = terminate_fail_hook;
    cfc::set_process_capture_hooks(hooks);
    out.assign("stale");
    t0 = std::chrono::steady_clock::now();
    st = cfc::run_process_capture(ping_long, 250ms, &out);
    const auto termfail_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                                 std::chrono::steady_clock::now() - t0)
                                 .count();
    cfc::set_process_capture_hooks(real_hooks);
    // ping -n 20 runs for ~19 s on its own, so disappearing within 1 s proves
    // the kill-on-close job terminated it after TerminateProcess was denied.
    check(st == cfc::ProcessStatus::ReapFailed && termfail_ms < 1500,
          "failed TerminateProcess is reported as ReapFailed, not a normal Timeout");
    check(wait_gone(ping_name, 1000),
          "the long-running ReapFailed child is terminated by the kill-on-close job (no orphan)");

    // 4. WaitForSingleObject fails with WAIT_FAILED: terminate still runs, but
    // the unconfirmed exit must surface as ReapFailed, not Timeout/Failed/Ok.
    hooks = {};
    hooks.wait_for_single_object = wait_fail_hook;
    cfc::set_process_capture_hooks(hooks);
    out.assign("stale");
    t0 = std::chrono::steady_clock::now();
    st = cfc::run_process_capture(ping_long, 2000ms, &out);
    const auto waitfail_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                                 std::chrono::steady_clock::now() - t0)
                                 .count();
    cfc::set_process_capture_hooks(real_hooks);
    check(st == cfc::ProcessStatus::ReapFailed && waitfail_ms < 1200,
          "WaitForSingleObject WAIT_FAILED is surfaced as ReapFailed, not Timeout/Failed/Ok");
    check(wait_gone(ping_name, 1000),
          "after the injected wait failure the child was still terminated and is gone");

    // 5. A wait failure followed by a confirmed termination is an error path
    // (Failed), never Ok or Timeout, and the child is confirmed gone.
    g_wait_fail_first_calls.store(0);
    hooks = {};
    hooks.wait_for_single_object = wait_fail_first_call;
    cfc::set_process_capture_hooks(hooks);
    out.assign("stale");
    st = cfc::run_process_capture(ping_long, 2000ms, &out);
    cfc::set_process_capture_hooks(real_hooks);
    check(st == cfc::ProcessStatus::Failed && g_wait_fail_first_calls.load() >= 1,
          "a wait failure followed by confirmed termination returns Failed (never Ok/Timeout)");
    check(wait_gone(ping_name, 1000),
          "wait-failure-then-reap path terminates and confirms the child exit");

    // 6. The exit code is read only after a confirmed exit; a failing
    // GetExitCodeProcess is an explicit ReapFailed error, not Ok.
    hooks = {};
    hooks.get_exit_code_process = exit_code_fail_hook;
    cfc::set_process_capture_hooks(hooks);
    out.assign("stale");
    st = cfc::run_process_capture(exit0_cmd, 3000ms, &out);
    cfc::set_process_capture_hooks(real_hooks);
    check(st == cfc::ProcessStatus::ReapFailed,
          "GetExitCodeProcess failure after a confirmed exit returns ReapFailed, not Ok");
    check(!process_name_running(cmd_name),
          "exit-code failure path still closes and reaps the confirmed-exited child");

    std::filesystem::remove_all(dir, ec);
}

// P2/P3 regressions for run_process_capture():
// - non-EOF PeekNamedPipe/ReadFile failures (and a zero-byte successful read)
//   mark the capture Failed instead of trusting the child's exit code;
// - ERROR_BROKEN_PIPE from either API is accepted as normal pipe EOF;
// - only NUL stdin and the stdout/stderr pipe write end are inherited, not
//   every inheritable handle in the parent.
void test_process_capture_pipe_errors_and_handle_scope() {
    wchar_t sys[MAX_PATH]{};
    const UINT n = ::GetSystemDirectoryW(sys, MAX_PATH);
    const std::wstring sysdir = n ? std::wstring(sys, n) : std::wstring();
    const std::wstring cmd_exe = sysdir + L"\\cmd.exe";
    const std::wstring echo_cmd =
        L"\"" + cmd_exe + L"\" /d /s /c \"echo pipe-marker & exit /b 0\"";
    const std::wstring silent_cmd = L"\"" + cmd_exe + L"\" /d /s /c \"exit /b 0\"";
    const cfc::ProcessCaptureHooks real_hooks{};
    std::string out;
    cfc::ProcessStatus st = cfc::ProcessStatus::Ok;

    // 1. PeekNamedPipe failure other than ERROR_BROKEN_PIPE -> Failed.
    g_peek_fail_calls.store(0);
    cfc::ProcessCaptureHooks hooks{};
    hooks.peek_named_pipe = peek_access_denied_hook;
    cfc::set_process_capture_hooks(hooks);
    out.assign("stale");
    st = cfc::run_process_capture(silent_cmd, 3000ms, &out);
    cfc::set_process_capture_hooks(real_hooks);
    check(st == cfc::ProcessStatus::Failed && g_peek_fail_calls.load() >= 1 &&
              out.find("stale") == std::string::npos,
          "PeekNamedPipe failure other than ERROR_BROKEN_PIPE marks capture Failed");

    // 2. A normal closed anonymous pipe reported by PeekNamedPipe is EOF.
    hooks = {};
    hooks.peek_named_pipe = peek_broken_pipe_hook;
    cfc::set_process_capture_hooks(hooks);
    out.assign("stale");
    st = cfc::run_process_capture(silent_cmd, 3000ms, &out);
    cfc::set_process_capture_hooks(real_hooks);
    check(st == cfc::ProcessStatus::Ok && out.find("stale") == std::string::npos,
          "PeekNamedPipe ERROR_BROKEN_PIPE is accepted as normal pipe EOF");

    // 3. ReadFile failure other than ERROR_BROKEN_PIPE -> Failed even though
    // the child itself exits 0.
    g_read_fail_calls.store(0);
    hooks = {};
    hooks.read_file = read_access_denied_hook;
    cfc::set_process_capture_hooks(hooks);
    out.assign("stale");
    st = cfc::run_process_capture(echo_cmd, 3000ms, &out);
    cfc::set_process_capture_hooks(real_hooks);
    check(st == cfc::ProcessStatus::Failed && g_read_fail_calls.load() >= 1 &&
              out.find("stale") == std::string::npos,
          "ReadFile failure other than ERROR_BROKEN_PIPE marks capture Failed despite exit 0");

    // 4. ERROR_BROKEN_PIPE from ReadFile is normal EOF, not a capture error.
    g_read_fail_calls.store(0);
    hooks = {};
    hooks.read_file = read_broken_pipe_hook;
    cfc::set_process_capture_hooks(hooks);
    out.assign("stale");
    st = cfc::run_process_capture(echo_cmd, 3000ms, &out);
    cfc::set_process_capture_hooks(real_hooks);
    check(st == cfc::ProcessStatus::Ok && g_read_fail_calls.load() >= 1 &&
              out.find("stale") == std::string::npos,
          "ReadFile ERROR_BROKEN_PIPE is accepted as normal pipe EOF");

    // 5. A successful ReadFile that returns 0 bytes is not pipe EOF.
    g_read_fail_calls.store(0);
    hooks = {};
    hooks.read_file = read_zero_bytes_hook;
    cfc::set_process_capture_hooks(hooks);
    out.assign("stale");
    st = cfc::run_process_capture(echo_cmd, 3000ms, &out);
    cfc::set_process_capture_hooks(real_hooks);
    check(st == cfc::ProcessStatus::Failed && g_read_fail_calls.load() >= 1 &&
              out.find("stale") == std::string::npos,
          "ReadFile returning 0 bytes marks capture Failed instead of normal EOF");

    // 6. Handle inheritance scope: an unrelated inheritable pipe write end
    // must not leak into the child. The hook closes the parent's copy right
    // after CreateProcessW (while the child is suspended) and peeks the pipe.
    SECURITY_ATTRIBUTES sa{};
    sa.nLength = sizeof(sa);
    sa.bInheritHandle = TRUE;
    HANDLE extra_rd = nullptr;
    HANDLE extra_wr = nullptr;
    const BOOL pipe_created = ::CreatePipe(&extra_rd, &extra_wr, &sa, 0) != 0;
    check(pipe_created, "inheritance scope test creates an inheritable extra pipe");
    if (pipe_created) {
        ::SetHandleInformation(extra_rd, HANDLE_FLAG_INHERIT, 0);
        g_inherit_probe_read = extra_rd;
        g_inherit_probe_write = extra_wr;
        g_inherit_probe_called = false;
        g_inherit_probe_error = 0;
        hooks = {};
        hooks.process_created = inherit_scope_probe_created;
        cfc::set_process_capture_hooks(hooks);
        out.clear();
        st = cfc::run_process_capture(silent_cmd, 3000ms, &out);
        cfc::set_process_capture_hooks(real_hooks);
        check(st == cfc::ProcessStatus::Ok && g_inherit_probe_called &&
                  g_inherit_probe_error == ERROR_BROKEN_PIPE,
              "child inherits only the stdin/stdout handles, not other inheritable handles");
        if (g_inherit_probe_write) {
            ::CloseHandle(g_inherit_probe_write);
            g_inherit_probe_write = nullptr;
        }
        ::CloseHandle(extra_rd);
        g_inherit_probe_read = nullptr;
    }
}

void test_engine_config_copy_and_concurrent_reload() {
    const auto base = std::filesystem::temp_directory_path() / "cfc_control_tests" / "engine_config";
    std::error_code ec;
    std::filesystem::remove_all(base, ec);
    std::filesystem::create_directories(base, ec);
    const std::string config_path = (base / "config.toml").string();
    auto curves = cfc::default_curves();
    curves.interval_sec = 1;
    curves.show_rpm = false;
    curves.show_power = false;
    check(cfc::save_curves((base / "curve.toml").string(), curves),
          "engine config fixture writes curve.toml");

    auto fake_ec = std::make_shared<EngineFakeEc>();
    auto fake_sensors = std::make_shared<EngineFakeSensors>();
    cfc::set_backend_factories(
        [fake_ec](const std::string&) -> std::shared_ptr<cfc::IEc> { return fake_ec; },
        [fake_sensors](const std::string&, const std::string&)
            -> std::shared_ptr<cfc::ISensors> { return fake_sensors; });
    cfc::Engine engine;
    check(!engine.config().has_value(), "engine config is empty before the first configuration load");

    std::string err;
    bool started = engine.start(config_path, &err);
    check(started && engine.config().has_value(),
          "engine exposes a config copy after a successful start");
    if (started) {
        auto copy = engine.config();
        const bool original_flag = copy->pcie_saving;
        copy->pcie_saving = !original_flag;
        copy->cpu.max_speed = 7;
        const auto again = engine.config();
        check(again && again->pcie_saving == original_flag && again->cpu.max_speed != 7,
              "mutating the returned config copy does not affect the engine's configuration");
        engine.stop();
        check(engine.config().has_value(), "engine keeps the last config available after stop");

        const bool wrote_flag = cfc::update_config_flag(config_path, "pcie_saving", true);
        started = engine.start(config_path, &err);
        check(wrote_flag && started && engine.config() && engine.config()->pcie_saving,
              "engine config copy reflects a config.toml reload");
    }

    if (started) {
        std::atomic<bool> stop_readers{false};
        std::atomic<bool> readers_ok{true};
        std::vector<std::jthread> readers;
        for (int i = 0; i < 3; ++i) {
            readers.emplace_back([&] {
                while (!stop_readers.load(std::memory_order_acquire)) {
                    const auto cfg = engine.config();
                    if (!cfg)
                        continue;
                    // Touch every copy-owned member so a torn read while
                    // start() reloads cfg_ would be visible here.
                    const bool ranges_ok =
                        cfg->cpu.max_speed >= 0 && cfg->cpu.max_speed <= 100 &&
                        cfg->gpu.max_speed >= 0 && cfg->gpu.max_speed <= 100 &&
                        cfg->gpu_cpu_only.max_speed >= 0 && cfg->gpu_cpu_only.max_speed <= 100 &&
                        cfg->cpu_temp_source.size() <= 32 && cfg->ec_backend.size() <= 32 &&
                        cfg->temp_source.size() <= 32 && cfg->gpu_detect.sleep_temp >= 0 &&
                        cfg->gpu_detect.sleep_temp <= 150;
                    if (!ranges_ok)
                        readers_ok.store(false, std::memory_order_relaxed);
                }
            });
        }
        bool reloads_ok = true;
        for (int i = 0; i < 4; ++i) {
            const bool flag = (i % 2) == 0;
            std::string reload_err;
            if (!cfc::update_config_flag(config_path, "pcie_saving", flag) ||
                !engine.start(config_path, &reload_err)) {
                reloads_ok = false;
                break;
            }
            const auto cfg = engine.config();
            if (!cfg || cfg->pcie_saving != flag)
                reloads_ok = false;
        }
        stop_readers.store(true, std::memory_order_release);
        readers.clear(); // joins before engine.stop()
        engine.stop();
        check(reloads_ok && readers_ok.load(),
              "concurrent config reads stay consistent while config.toml reloads");
    }
    cfc::set_backend_factories({}, {});
    std::filesystem::remove_all(base, ec);
}

// ---- WMI duty readback verification (deterministic fake WMI I/O) -----------
//
// The fake EC applies a written duty immediately (or after apply_delay), holds
// a raw report[2] and records auto hand-backs. It drives the real WmiEc code
// through make_wmi_ec_with_io(), so the watchdog runs unmodified.

struct FakeWmiIo {
    mutable std::mutex mu;
    int report[2] = {40, 40};
    int last_written[2] = {40, 40};
    bool pending = false;
    Clock::time_point apply_at{};
    std::chrono::milliseconds apply_delay{0};
    bool ignore_writes = false;
    int stale_reads = 0;
    std::atomic<bool> fail_reads{false};
    std::atomic<bool> fail_writes{false};
    std::atomic<bool> timeout_latch{false};
    std::atomic<int> set_duty_calls{0};
    std::atomic<int> read_calls{0};
    std::atomic<int> auto_calls{0};
    std::atomic<unsigned> auto_mask{0};

    static FakeWmiIo*& current() {
        static FakeWmiIo* io = nullptr;
        return io;
    }

    int report_of(int fan) const {
        std::lock_guard lock(mu);
        return report[fan - 1];
    }
};

bool fake_wmi_open(std::string*) { return FakeWmiIo::current() != nullptr; }

bool fake_wmi_read_fan_info(int fan, cfc::wmi::FanInfo* out) {
    FakeWmiIo* fake = FakeWmiIo::current();
    if (!fake || !out || fan < 1 || fan > 2)
        return false;
    std::lock_guard lock(fake->mu);
    ++fake->read_calls;
    if (fake->fail_reads.load())
        return false;
    if (fake->stale_reads > 0) {
        --fake->stale_reads; // one corrupt read: report the pre-write duty
    } else if (fake->pending && Clock::now() >= fake->apply_at) {
        fake->report[0] = fake->last_written[0];
        fake->report[1] = fake->last_written[1];
        fake->pending = false;
    }
    out->duty = fake->report[fan - 1];
    out->local_c = 45;
    out->remote_c = 45;
    return true;
}

bool fake_wmi_read_device(std::uint8_t* out, std::size_t size) {
    if (!out)
        return false;
    std::memset(out, 0, size);
    return true;
}

bool fake_wmi_set_duty(int d1, int d2) {
    FakeWmiIo* fake = FakeWmiIo::current();
    if (!fake)
        return false;
    std::lock_guard lock(fake->mu);
    ++fake->set_duty_calls;
    if (fake->fail_writes.load())
        return false;
    if (fake->ignore_writes)
        return true; // accepted by the BIOS, but the fan never follows
    fake->last_written[0] = d1;
    fake->last_written[1] = d2;
    if (fake->apply_delay.count() <= 0) {
        fake->report[0] = d1;
        fake->report[1] = d2;
        fake->pending = false;
    } else {
        fake->pending = true;
        fake->apply_at = Clock::now() + fake->apply_delay;
    }
    return true;
}

bool fake_wmi_set_auto(unsigned mask) {
    FakeWmiIo* fake = FakeWmiIo::current();
    if (!fake)
        return false;
    ++fake->auto_calls;
    fake->auto_mask.fetch_or(mask);
    return true;
}

bool fake_wmi_unresponsive() {
    FakeWmiIo* fake = FakeWmiIo::current();
    return fake && fake->timeout_latch.load();
}

cfc::WmiEcIo fake_wmi_io() {
    return cfc::WmiEcIo{&fake_wmi_open,      &fake_wmi_read_fan_info, &fake_wmi_read_device,
                        &fake_wmi_set_duty,  &fake_wmi_set_auto,      &fake_wmi_unresponsive};
}

// A slew-limited ramp writes a new duty every control tick. The readback
// always equals the MOST RECENT write; the old watchdog compared it with a
// 450-650 ms old sample and latched a bogus "EC backend is unresponsive after an
// operation timeout" in the middle of every ramp.
void test_wmi_ec_ramp_follows_latest_write_without_latch() {
    FakeWmiIo fake;
    FakeWmiIo::current() = &fake;
    auto ec = cfc::make_wmi_ec_with_io(fake_wmi_io(), {60ms, 50ms});
    std::string err;
    check(ec->init(&err), "wmi ramp: fake WMI backend opens");
    int writes = 0;
    for (int step = 0; step <= 50; ++step) {
        if (ec->set_speed(1, 30 + step) != 0)
            break;
        ++writes;
        std::this_thread::sleep_for(20ms);
    }
    check(writes == 51, "wmi ramp: 51 slew-limited writes are accepted");
    std::this_thread::sleep_for(250ms);
    check(!ec->unresponsive() && ec->fault_kind() == cfc::EcFault::None &&
              fake.auto_calls.load() == 0 && fake.set_duty_calls.load() == 51,
          "wmi ramp: a fan that follows the latest write never latches a fault or hands back to auto");
    check(fake.report_of(1) == 80 * 255 / 100 && fake.report_of(2) == 40,
          "wmi ramp: readback matches the final duty of the ramp");
    ec.reset();
    FakeWmiIo::current() = nullptr;
}

// A fan that ignores manual writes must still latch - but as a readback
// mismatch, with one repair re-send first, and never as an EC timeout.
void test_wmi_ec_ignored_write_latches_verify_mismatch() {
    FakeWmiIo fake;
    fake.ignore_writes = true;
    FakeWmiIo::current() = &fake;
    auto ec = cfc::make_wmi_ec_with_io(fake_wmi_io(), {30ms, 20ms});
    std::string err;
    check(ec->init(&err), "wmi mismatch: fake WMI backend opens");
    check(ec->set_speed(1, 80) == 0, "wmi mismatch: first write is accepted by the BIOS");
    const bool latched = wait_until([&] { return ec->unresponsive(); }, 2000ms);
    check(latched, "wmi mismatch: a fan that ignores writes latches the backend");
    check(ec->fault_kind() == cfc::EcFault::VerifyMismatch,
          "wmi mismatch: reason is duty readback mismatch, not timeout");
    check((fake.auto_mask.load() & 0x0Fu) == 0x0Fu ||
              wait_until([&] { return (fake.auto_mask.load() & 0x0Fu) == 0x0Fu; }, 500ms),
          "wmi mismatch: latching restores EC auto on all four fans");
    check(fake.set_duty_calls.load() >= 2,
          "wmi mismatch: the same duty is re-sent once before latching");
    check(ec->set_speed(1, 50) == -1, "wmi mismatch: latched backend rejects further writes");

    // The same latch behind the timed wrapper keeps its reason: only a real
    // deadline expiry may surface as EcFault::Timeout.
    FakeWmiIo timed_fake;
    timed_fake.ignore_writes = true;
    FakeWmiIo::current() = &timed_fake;
    auto timed = cfc::make_timed_ec(
        cfc::make_wmi_ec_with_io(fake_wmi_io(), {30ms, 20ms}), 2000ms);
    check(timed->init(&err) && timed->set_speed(1, 80) == 0,
          "timed wmi mismatch: wrapped backend accepts the first write");
    const bool timed_latched = wait_until([&] { return timed->unresponsive(); }, 2000ms);
    check(timed_latched && timed->fault_kind() == cfc::EcFault::VerifyMismatch,
          "timed wmi mismatch: TimedEc forwards the inner VerifyMismatch reason");
    timed.reset();
    ec.reset();
    FakeWmiIo::current() = nullptr;
}

// A slow EC (readback lags behind the write) and a single corrupt readback are
// transient and must not latch the backend.
void test_wmi_ec_delayed_apply_and_transient_readback_do_not_latch() {
    {
        FakeWmiIo fake;
        fake.apply_delay = 80ms;
        FakeWmiIo::current() = &fake;
        auto ec = cfc::make_wmi_ec_with_io(fake_wmi_io(), {60ms, 50ms});
        std::string err;
        check(ec->init(&err) && ec->set_speed(1, 80) == 0,
              "wmi delayed: write accepted by a slow EC");
        const bool read_twice = wait_until([&] { return fake.read_calls.load() >= 2; }, 1500ms);
        std::this_thread::sleep_for(250ms);
        check(read_twice && !ec->unresponsive() &&
                  ec->fault_kind() == cfc::EcFault::None && fake.auto_calls.load() == 0 &&
                  fake.report_of(1) == 80 * 255 / 100,
              "wmi delayed: readback that lands after the first check does not latch after the retry");
        ec.reset();
    }
    {
        FakeWmiIo fake;
        fake.stale_reads = 1;
        FakeWmiIo::current() = &fake;
        auto ec = cfc::make_wmi_ec_with_io(fake_wmi_io(), {30ms, 20ms});
        std::string err;
        check(ec->init(&err) && ec->set_speed(1, 80) == 0,
              "wmi transient: write accepted before a corrupt readback");
        const bool read_twice = wait_until([&] { return fake.read_calls.load() >= 3; }, 1500ms);
        std::this_thread::sleep_for(200ms);
        check(read_twice && !ec->unresponsive() &&
                  ec->fault_kind() == cfc::EcFault::None && fake.auto_calls.load() == 0,
              "wmi transient: one wrong readback followed by a good one does not latch");
        ec.reset();
    }
    FakeWmiIo::current() = nullptr;
}

// A failing readback query and rejected writes latch with their own reasons
// (ReadbackFailed / WriteFailed), not as a readback mismatch or timeout.
void test_wmi_ec_readback_and_write_failures_latch_their_reason() {
    {
        FakeWmiIo fake;
        FakeWmiIo::current() = &fake;
        auto ec = cfc::make_wmi_ec_with_io(fake_wmi_io(), {20ms, 10ms});
        std::string err;
        check(ec->init(&err), "wmi readback-fail: fake WMI backend opens");
        fake.fail_reads.store(true);
        check(ec->set_speed(1, 50) == 0, "wmi readback-fail: write accepted");
        const bool latched = wait_until([&] { return ec->unresponsive(); }, 1500ms);
        check(latched, "wmi readback-fail: two failed duty readbacks latch the backend");
        check(latched && ec->fault_kind() == cfc::EcFault::ReadbackFailed,
              "wmi readback-fail: reason is ReadbackFailed, not a mismatch or timeout");
        check((fake.auto_mask.load() & 0x0Fu) == 0x0Fu ||
                  wait_until([&] { return (fake.auto_mask.load() & 0x0Fu) == 0x0Fu; }, 500ms),
              "wmi readback-fail: latching restores EC auto on all four fans");
        ec.reset();
    }
    {
        FakeWmiIo fake;
        FakeWmiIo::current() = &fake;
        auto ec = cfc::make_wmi_ec_with_io(fake_wmi_io(), {20ms, 10ms});
        std::string err;
        check(ec->init(&err), "wmi write-fail: fake WMI backend opens");
        fake.fail_writes.store(true);
        const int first = ec->set_speed(1, 70);
        check(first == -1 && !ec->unresponsive(),
              "wmi write-fail: a single rejected write is retried, not latched");
        const int second = ec->set_speed(1, 70);
        check(second == -1 && ec->unresponsive() &&
                  ec->fault_kind() == cfc::EcFault::WriteFailed &&
                  (fake.auto_mask.load() & 0x0Fu) == 0x0Fu,
              "wmi write-fail: two rejected writes latch as WriteFailed and restore EC auto");
        ec.reset();
    }
    FakeWmiIo::current() = nullptr;
}

class FaultReasonEc final : public cfc::IEc {
public:
    bool init(std::string*) override { return true; }
    int set_speed(int, int) override { return 0; }
    int set_auto(int) override {
        auto_calls.fetch_add(1);
        return 0;
    }
    bool unresponsive() const override { return latched.load(); }
    cfc::EcFault fault_kind() const override {
        return latched.load() ? reason.load() : cfc::EcFault::None;
    }
    bool read_rpms(int* fan1_rpm, int* fan2_rpm) override {
        if (!fan1_rpm || !fan2_rpm)
            return false;
        *fan1_rpm = 1000;
        *fan2_rpm = 1100;
        return true;
    }
    const char* backend() const override { return "fault-reason-fake"; }
    std::atomic<bool> latched{false};
    std::atomic<cfc::EcFault> reason{cfc::EcFault::VerifyMismatch};
    std::atomic<int> auto_calls{0};
};

// Control must publish the backend's own fault reason in Snapshot so the UI
// does not label every EC latch as "EC 底层操作超时".
void test_control_snapshot_carries_ec_fault_reason() {
    const auto cfg = make_config(200);
    {
        auto curves = cfc::default_curves();
        curves.interval_sec = 1;
        curves.show_rpm = false;
        curves.show_power = false;
        FaultReasonEc ec;
        FakeSensors sensors;
        cfc::Control control(cfg, ec, sensors, &curves);
        std::string err;
        check(control.probe(&err), "fault reason: control probe succeeds");
        control.start(true);
        std::this_thread::sleep_for(60ms);
        ec.reason.store(cfc::EcFault::VerifyMismatch);
        ec.latched.store(true);
        const bool seen = wait_until(
            [&] {
                const auto snap = control.snapshot();
                return snap.ec_unresponsive && snap.ec_fault_reason == cfc::EcFault::VerifyMismatch;
            },
            1500ms);
        check(seen, "fault reason: Control snapshot reports VerifyMismatch, not a timeout");
        control.stop();
    }
    {
        auto curves = cfc::default_curves();
        curves.interval_sec = 1;
        curves.show_rpm = false;
        curves.show_power = false;
        auto shared = std::make_shared<BlockingEc::Shared>();
        auto timed = cfc::make_timed_ec(std::make_unique<BlockingEc>(shared), 80ms);
        FakeSensors sensors;
        cfc::Control control(cfg, *timed, sensors, &curves);
        std::string err;
        check(control.probe(&err), "fault reason timeout: control probe succeeds");
        control.start(true);
        const bool seen = wait_until(
            [&] {
                const auto snap = control.snapshot();
                return snap.ec_unresponsive && snap.ec_fault_reason == cfc::EcFault::Timeout;
            },
            1500ms);
        check(seen && timed->fault_kind() == cfc::EcFault::Timeout,
              "fault reason timeout: a real deadline expiry still reports Timeout");
        control.stop();
        shared->release = true;
        shared->cv.notify_all();
        std::weak_ptr<BlockingEc::Shared> observed = shared;
        shared.reset();
        wait_until([&] { return observed.expired(); }, 1800ms);
    }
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
    test_timed_sensors_keep_backend_alive_after_timeout();
    test_screenshot_capture_and_failure_paths();
    test_gpu_detection_classification();
    test_nvml_raw_return_code_mapping();
    test_nvml_load_failure_and_required_exports();
    test_reload_seeded_gpu_cache_does_not_bypass_guard();
    test_reload_seeded_cpu_cache_keeps_probe_reading();
    test_gpu_state_matrix_absent_stays_cpu_only();
    test_gpu_state_matrix_present_first_read_failure_guards_then_halts();
    test_gpu_state_matrix_present_first_read_failure_recovers();
    test_gpu_state_matrix_present_cache_then_failure_hands_back_to_ec();
    test_gpu_state_matrix_present_readable_uses_gpu_curve();
    test_timed_sensors_forward_unknown_gpu_presence();
    test_gpu_unknown_uses_conservative_guard_then_halts();
    test_gpu_unknown_but_readable_uses_gpu_curve();
    test_timed_sensors_forward_gpu_readings();
    test_sensor_timeout_latch_blocks_later_reloads();
    test_unknown_gpu_utilization_is_not_treated_as_idle();
    test_control_latches_hung_sensor_without_hanging();
    test_fan_assist_raises_auxiliary_fan_only();
    test_display_worker_is_visible_only();
    test_display_configure_ignores_non_display_changes();
    test_engine_rejects_hot_update_after_fault_latch();
    test_engine_config_copy_and_concurrent_reload();
    test_cpu_topology_cache_helper();
    test_process_capture_helper();
    test_process_capture_reap_confirmation_and_fault_injection();
    test_process_capture_pipe_errors_and_handle_scope();
    test_timed_ec_turns_exceptions_into_failed_replies();
    test_safety_temperature_bypasses_max_speed();
    test_wmi_ec_ramp_follows_latest_write_without_latch();
    test_wmi_ec_ignored_write_latches_verify_mismatch();
    test_wmi_ec_delayed_apply_and_transient_readback_do_not_latch();
    test_wmi_ec_readback_and_write_failures_latch_their_reason();
    test_control_snapshot_carries_ec_fault_reason();

    std::printf("\n%s (%d failure%s)\n", g_failures == 0 ? "PASS" : "FAIL", g_failures,
                g_failures == 1 ? "" : "s");
    return g_failures == 0 ? 0 : 1;
}
