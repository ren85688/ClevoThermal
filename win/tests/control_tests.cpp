// Integration tests for Control's scheduling, RPM gating and GPU process-query
// throttle. No hardware or driver is touched: the backends are small fakes.
#include "control.hpp"
#include "cpu_topology.hpp"
#include "dchu_mode.hpp"
#include "display_sensors.hpp"
#include "ec_timeout.hpp"
#include "ec_wmi.hpp"
#include "engine.hpp"
#include "gpu_detect.hpp"
#include "log.hpp"
#include "platform.hpp"
#include "screenshot.hpp"
#include "sensors.hpp"
#include "sensors_test_hooks.hpp"
#include "sensors_timeout.hpp"
#include "ui_retry.hpp"
#include "msr.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <cstdlib>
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
#include <map>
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
    curves.up_confirm_sec = 0; // test the raw slew ramp without upward confirmation
    curves.rate_limit = true;
    curves.up_rate = 100;
    curves.down_rate = 100;
    curves.tick_ms = 50;
    curves.show_rpm = false;
    curves.show_power = false;
    curves.cpu.points = {{0, 20}, {20, 20}, {90, 80}, {100, 80}};
    curves.gpu.points = curves.cpu.points;

    FakeEc ec;
    FakeSensors sensors;
    sensors.cpu_temp = 20;
    cfc::Control control(cfg, ec, sensors, &curves);
    std::string err;
    check(control.probe(&err), "probe for timed curve-ramp case");
    const int reads_after_probe = sensors.cpu_reads.load();
    control.start(true);
    const bool initial = wait_until(
        [&] {
            const auto s = control.snapshot();
            return s.fans[0].temp == 20 && ec.speed(1) == 20;
        },
        1200ms);
    check(initial && sensors.cpu_reads.load() == reads_after_probe + 1,
          "timed curve-ramp case starts directly at the initial curve target");
    check(ec.history(1) == std::vector<int>({20}),
          "cold-start first write is the computed curve target, not a 20% placeholder");

    sensors.cpu_temp = 90;
    const bool sampled = wait_until(
        [&] { return control.snapshot().fans[0].temp == 90; }, 4000ms);
    const int reads_at_target = sensors.cpu_reads.load();
    const bool reached = sampled && ec.wait_for_speed(1, 80, 6500ms);
    check(reached, "timed ticks finish the curve ramp before the next sample");
    check(reached && sensors.cpu_reads.load() == reads_at_target,
          "curve ramp reaches its target without waiting for another temperature sample");
    const auto history = ec.history(1);
    check(history.size() >= 4 && history.front() == 20 && history[1] > 20 && history[1] < 80,
          "first step after a stable wait is slew-limited instead of jumping to the target");
    control.stop();
}

void test_curve_upward_confirmation_ignores_short_spikes() {
    const auto cfg = make_config(200);
    auto curves = cfc::default_curves();
    curves.interval_sec = 1;
    curves.transition_c = 3;
    curves.up_confirm_sec = 2;
    curves.rate_limit = false;
    curves.tick_ms = 50;
    curves.show_rpm = false;
    curves.show_power = false;
    curves.cpu.points = {{0, 20}, {40, 20}, {60, 60}, {100, 60}};
    curves.gpu.points = curves.cpu.points;

    FakeEc ec;
    FakeSensors sensors;
    sensors.cpu_temp = 40;
    cfc::Control control(cfg, ec, sensors, &curves);
    std::string err;
    check(control.probe(&err), "probe for upward confirmation case");
    control.start(true);
    const bool initial = wait_until(
        [&] {
            const auto snap = control.snapshot();
            return snap.fans[0].temp == 40 && ec.speed(1) == 20;
        },
        1500ms);
    check(initial, "upward confirmation: initial target applies immediately");

    // A one-sample spike that ends before up_confirm_sec must not start a ramp.
    sensors.cpu_temp = 60;
    const bool spike_seen = wait_until(
        [&] { return control.snapshot().fans[0].temp == 60; }, 2000ms);
    std::this_thread::sleep_for(300ms);
    sensors.cpu_temp = 40;
    const bool back = wait_until(
        [&] { return control.snapshot().fans[0].temp == 40; }, 2000ms);
    std::this_thread::sleep_for(300ms);
    bool ramped = false;
    for (const int speed : ec.history(1)) {
        if (speed > 20)
            ramped = true;
    }
    check(spike_seen && back && !ramped && control.snapshot().fans[0].base_target == 20,
          "short temperature spike never raises the fan target or starts a ramp");

    // The same temperature held beyond up_confirm_sec is a real load and applies.
    sensors.cpu_temp = 60;
    const bool confirmed = wait_until([&] { return ec.speed(1) == 60; }, 4500ms);
    check(confirmed && control.snapshot().fans[0].base_target == 60,
          "sustained temperature rise is applied after the confirmation window");

    // Cooling is never delayed by the upward confirmation rule.
    sensors.cpu_temp = 40;
    const bool cooled = wait_until([&] { return ec.speed(1) == 20; }, 2000ms);
    check(cooled, "temperature drop returns to the lower curve target immediately");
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
    // A legacy 30 s configuration must not leave the GPU blind for 30 s.
    sensors.gpu_temp = 95;
    sensors.gpu_util = 100;
    check(wait_until([&] { return ec.speed(2) == 100 &&
                                  control.snapshot().fans[1].temp == 95; }, 7500ms),
          "idle GPU wake resumes metering and emergency cooling within bounded pause");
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
    using cfc::PciGpuEvidence;
    check(cfc::classify_gpu_detection(NvmlProbe::NoLibrary, false, false, false) ==
              GpuPresence::Unknown,
          "GPU classification: missing driver interfaces alone do not prove absence");
    check(cfc::classify_gpu_detection(NvmlProbe::NoLibrary, false, false, false,
                                     PciGpuEvidence::DiscreteCandidate) == GpuPresence::Unknown,
          "GPU classification: driverless PCI display device remains guarded");
    check(cfc::classify_gpu_detection(NvmlProbe::NoLibrary, false, false, false,
                                     PciGpuEvidence::IntegratedOnly) == GpuPresence::Absent,
          "GPU classification: integrated-only PCI evidence permits CPU-only mode");
    check(cfc::classify_gpu_detection(NvmlProbe::NoDevice, false, false, false) ==
              GpuPresence::Unknown,
          "GPU classification: NVML no-device alone is not hardware absence");
    check(cfc::classify_gpu_detection(NvmlProbe::NoDevice, true, false, false,
                                     PciGpuEvidence::IntegratedOnly) == GpuPresence::Absent,
          "GPU classification: integrated-only hardware and NVML no-device confirm absence");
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
                                      false, cfc::PciGpuEvidence::IntegratedOnly) == GpuPresence::Absent,
          "raw NVML code 6 with integrated-only PCI evidence reaches Absent");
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
              cfc::classify_gpu_detection(NvmlProbe::NoLibrary, false, false, false,
                                           cfc::PciGpuEvidence::IntegratedOnly) ==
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
    check(ec.history(2) == std::vector<int>({100}),
          "fan 2 immediately receives emergency 100%, never the stale seeded duty");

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
    check(fan1_hist == std::vector<int>({25}),
          "fan 1 is never disturbed by the guard or its release (cold-start history is only 25)");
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
    check(ec.history(2) == std::vector<int>({45}),
          "fan 2 never saw a 100% guard or CPU-only duty before the EC hand-back (cold-start history is only 45)");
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
    check(ec.history(1) == std::vector<int>({25}) &&
              ec.history(2) == std::vector<int>({45}),
          "sync cold start writes each fan's curve target directly (no 20% placeholder)");
    control.stop();
}

// Minimal asynchronous sensor backend whose first GPU meter query stays
// pending until released, used to verify startup takeover gating.
class StartupGateSensors final : public cfc::ISensors, public cfc::IAuxSensorPoller {
public:
    bool open(std::string*) override { return true; }
    std::optional<int> cpu_temp_c() override { return 45; }
    std::optional<std::uint64_t> cpu_energy_uj() override { return std::nullopt; }
    cfc::GpuPresence gpu_presence() const override { return cfc::GpuPresence::Present; }
    cfc::QueryStatus gpu_meter(cfc::GpuMeter* out) override {
        if (out)
            *out = {60, 20.0, 100, true};
        return cfc::QueryStatus::Ok;
    }
    cfc::QueryStatus gpu_clients(const std::vector<std::string>&,
                                 cfc::GpuProcList*) override {
        return cfc::QueryStatus::Failed;
    }
    std::string temp_source_name() const override { return "startup-gate"; }

    cfc::AuxStartStatus start_energy() override { return cfc::AuxStartStatus::Unavailable; }
    cfc::AuxPollStatus poll_energy(std::optional<std::uint64_t>*) override {
        return cfc::AuxPollStatus::Idle;
    }
    cfc::AuxStartStatus start_gpu_meter() override {
        std::lock_guard lock(mu_);
        if (gpu_started_)
            return cfc::AuxStartStatus::Busy;
        gpu_started_ = true;
        entered.store(true, std::memory_order_release);
        return cfc::AuxStartStatus::Started;
    }
    cfc::AuxPollStatus poll_gpu_meter(cfc::GpuMeter* out) override {
        std::lock_guard lock(mu_);
        if (!gpu_started_)
            return cfc::AuxPollStatus::Idle;
        if (!release.load(std::memory_order_acquire))
            return cfc::AuxPollStatus::Pending;
        if (out)
            *out = {60, 20.0, 100, true};
        gpu_started_ = false;
        return cfc::AuxPollStatus::Ok;
    }
    cfc::AuxStartStatus start_gpu_clients(const std::vector<std::string>&) override {
        return cfc::AuxStartStatus::Unavailable;
    }
    cfc::AuxPollStatus poll_gpu_clients(cfc::GpuProcList*) override {
        return cfc::AuxPollStatus::Idle;
    }

    std::atomic<bool> entered{false};
    std::atomic<bool> release{false};

private:
    std::mutex mu_;
    bool gpu_started_ = false;
};

// Startup pause: while the first asynchronous GPU temperature read is still in
// flight, neither fan thread exists and no EC duty is written. Once the reading
// arrives, the first writes are the actual curve targets, not 20% then 100%.
void test_async_gpu_startup_pauses_ec_until_temperature_ready() {
    const auto cfg = make_config(200);
    auto curves = cfc::default_curves();
    curves.interval_sec = 5;
    curves.transition_c = 0;
    curves.up_confirm_sec = 0;
    curves.rate_limit = false;
    curves.show_rpm = false;
    curves.show_power = false;
    curves.cpu.points = {{0, 25}, {100, 25}};
    curves.gpu.points = {{0, 45}, {100, 45}};

    StartupGateSensors sensors;
    FakeEc ec;
    cfc::Control control(cfg, ec, sensors, &curves);
    std::string err;
    check(control.probe(&err), "startup pause: probe succeeds");
    std::thread starter([&] { control.start(true); });
    const bool blocked = wait_until([&] { return sensors.entered.load(); }, 1500ms);
    std::this_thread::sleep_for(150ms);
    const auto waiting_snap = control.snapshot();
    check(blocked && ec.history(1).empty() && ec.history(2).empty() && ec.is_auto(1) &&
              ec.is_auto(2) && control.snapshot_sequence() == 0 &&
              waiting_snap.fans[0].speed == 0,
          "startup pause: no EC duty write or snapshot occurs while the first GPU read is pending");

    sensors.release.store(true, std::memory_order_release);
    starter.join();
    const bool ready = wait_until(
        [&] {
            const auto s = control.snapshot();
            return s.gpu_mode && s.fans[1].temp == 60 && ec.speed(1) == 25 && ec.speed(2) == 45;
        },
        2000ms);
    check(ready, "startup pause: takeover starts once the GPU temperature is ready");
    check(ec.history(1) == std::vector<int>({25}) &&
              ec.history(2) == std::vector<int>({45}),
          "startup pause: first writes go straight to the curve targets (no 20% placeholder or 100% guard)");
    control.stop();
}

// Failure fallback: if the asynchronous startup GPU read fails, the existing
// conservative guard still takes over (fan 2 100%, fan 1 on its CPU curve).
void test_async_gpu_startup_failure_falls_back_to_conservative_guard() {
    const auto cfg = make_config(200);
    cfc::Config limited = cfg;
    limited.gpu.max_speed = 50;
    limited.gpu_cpu_only.max_speed = 50;
    auto curves = cfc::default_curves();
    curves.interval_sec = 1;
    curves.transition_c = 0;
    curves.up_confirm_sec = 0;
    curves.rate_limit = true;
    curves.show_rpm = false;
    curves.show_power = false;
    curves.cpu.points = {{0, 20}, {100, 20}};
    curves.gpu.points = {{0, 30}, {100, 30}};

    auto inner = std::make_unique<OkSensors>();
    inner->presence = cfc::GpuPresence::Present;
    inner->fail_gpu = true;
    auto timed = cfc::make_timed_sensors(std::move(inner), std::chrono::milliseconds(1000), false);
    FakeEc ec;
    std::string err;
    check(timed->open(&err), "async startup fallback: timed sensors open");
    cfc::Control control(limited, ec, *timed, &curves);
    check(control.probe(&err), "async startup fallback: probe succeeds");
    control.start(true);
    const bool guarded = wait_until(
        [&] {
            const auto s = control.snapshot();
            return s.gpu_presence == cfc::GpuPresence::Present && !s.gpu_mode &&
                   s.fans[1].conservative_full;
        },
        2000ms);
    const auto snap = control.snapshot();
    check(guarded && snap.fans[1].curve_target == 100 && snap.fans[0].curve_target == 20,
          "async startup fallback: failed preflight still marks the conservative guard on fan 2 only");
    check(ec.wait_for_speed(2, 100, 1500ms) && ec.wait_for_speed(1, 20, 1500ms),
          "async startup fallback: conservative guard forces fan 2 to 100% and fan 1 follows its CPU curve");
    check(ec.history(2) == std::vector<int>({100}) &&
              ec.history(1) == std::vector<int>({20}),
          "async startup fallback: first writes go directly to the guard/CPU targets");
    control.stop();
    timed.reset();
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
        cpu_reads.fetch_add(1);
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
    std::atomic<int> cpu_reads{0};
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

std::wstring test_executable_path() {
    wchar_t path[32768]{};
    const DWORD length = ::GetModuleFileNameW(nullptr, path, static_cast<DWORD>(std::size(path)));
    if (!length || length >= std::size(path))
        throw std::runtime_error("cannot locate test executable");
    return std::wstring(path, length);
}

void test_process_capture_helper() {
    wchar_t sys[MAX_PATH]{};
    const UINT n = ::GetSystemDirectoryW(sys, MAX_PATH);
    const std::wstring sysdir = n ? std::wstring(sys, n) : std::wstring();
    const std::wstring cmd_exe = sysdir + L"\\cmd.exe";
    const std::wstring ping_exe = test_executable_path(); // deterministic sleep child, no network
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

    const std::wstring timeout_cmd = L"\"" + ping_exe + L"\" --cfc-test-sleep";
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
    const std::wstring ping_exe = test_executable_path(); // deterministic sleep child, no network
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
    const std::wstring ping_long = L"\"" + ping_copy.wstring() + L"\" --cfc-test-sleep";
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
    // The test sleep child runs for 20 s on its own, so disappearing within 1 s proves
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
    // set_auto hand-back behaviour: when ignore_set_auto is true the EC
    // accepts the call (method id returned) but the duty readback never leaves
    // the manual value. Otherwise the readback switches to auto_value after
    // auto_switch_after_reads read_fan_info calls (0 = immediately on set_auto).
    bool ignore_set_auto = false;
    unsigned ignore_set_auto_mask = 0; // per-fan: bit 0 = fan 1, bit 1 = fan 2
    int auto_value[2] = {30, 30};
    int auto_switch_after_reads = 0;
    bool auto_pending[2] = {false, false};
    int auto_switch_countdown[2] = {0, 0};
    // Optional direct Auto/Manual state field: -1 unknown, 0 Manual, 1 Auto.
    int direct_auto_mode[2] = {-1, -1};
    std::atomic<bool> fail_reads{false};
    std::atomic<bool> fail_writes{false};
    std::atomic<bool> timeout_latch{false};
    std::atomic<int> set_duty_calls{0};
    struct WriteRecord {
        int d1 = 0;
        int d2 = 0;
    };
    std::vector<WriteRecord> writes;
    std::atomic<int> read_calls{0};
    std::atomic<int> auto_calls{0};
    std::atomic<unsigned> auto_mask{0};
    std::array<std::atomic<int>, 2> auto_fan_calls{0, 0};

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
    if (fake->fail_reads.load() || fake->timeout_latch.load())
        return false;
    if (fake->stale_reads > 0) {
        --fake->stale_reads; // one corrupt read: report the pre-write duty
    } else if (fake->pending && Clock::now() >= fake->apply_at) {
        fake->report[0] = fake->last_written[0];
        fake->report[1] = fake->last_written[1];
        fake->pending = false;
    }
    const bool ignore_auto = fake->ignore_set_auto ||
                             (fake->ignore_set_auto_mask & (1u << (fan - 1))) != 0;
    if (fake->auto_pending[fan - 1] && !ignore_auto) {
        if (fake->auto_switch_countdown[fan - 1] > 0) {
            if (--fake->auto_switch_countdown[fan - 1] == 0)
                fake->report[fan - 1] = fake->auto_value[fan - 1];
        } else {
            fake->report[fan - 1] = fake->auto_value[fan - 1];
        }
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
    if (fake->fail_writes.load() || fake->timeout_latch.load())
        return false;
    if (fake->ignore_writes)
        return true; // accepted by the BIOS, but the fan never follows
    fake->auto_pending[0] = false;
    fake->auto_pending[1] = false;
    fake->last_written[0] = d1;
    fake->last_written[1] = d2;
    fake->writes.push_back(FakeWmiIo::WriteRecord{d1, d2});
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
    std::lock_guard lock(fake->mu);
    ++fake->auto_calls;
    fake->auto_mask.fetch_or(mask);
    if (fake->timeout_latch.load())
        return false;
    for (int f = 0; f < 2; ++f) {
        if ((mask & (1u << f)) == 0)
            continue;
        ++fake->auto_fan_calls[f];
        const bool ignore_auto = fake->ignore_set_auto ||
                                 (fake->ignore_set_auto_mask & (1u << f)) != 0;
        if (ignore_auto) {
            fake->auto_pending[f] = false;
            continue;
        }
        fake->auto_pending[f] = true;
        fake->auto_switch_countdown[f] = fake->auto_switch_after_reads;
        if (fake->auto_switch_countdown[f] <= 0)
            fake->report[f] = fake->auto_value[f];
    }
    return true;
}

bool fake_wmi_unresponsive() {
    FakeWmiIo* fake = FakeWmiIo::current();
    return fake && fake->timeout_latch.load();
}

int fake_wmi_read_auto_mode(int fan) {
    FakeWmiIo* fake = FakeWmiIo::current();
    if (!fake || fan < 1 || fan > 2)
        return -1;
    std::lock_guard lock(fake->mu);
    return fake->direct_auto_mode[fan - 1];
}

cfc::WmiEcIo fake_wmi_io() {
    return cfc::WmiEcIo{&fake_wmi_open,      &fake_wmi_read_fan_info, &fake_wmi_read_device,
                        &fake_wmi_set_duty,  &fake_wmi_set_auto,      &fake_wmi_unresponsive};
}

cfc::WmiEcIo fake_wmi_io_with_direct_mode() {
    cfc::WmiEcIo io = fake_wmi_io();
    io.read_auto_mode = &fake_wmi_read_auto_mode;
    return io;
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
void test_wmi_continuous_writes_are_checked() {
    FakeWmiIo fake;
    fake.ignore_writes = true;
    FakeWmiIo::current() = &fake;
    auto ec = cfc::make_wmi_ec_with_io(fake_wmi_io(), {60ms, 30ms});
    std::string err;
    check(ec->init(&err), "continuous write verification: WMI init succeeds");
    const auto deadline = Clock::now() + 4500ms;
    int i = 0;
    while (Clock::now() < deadline && !ec->unresponsive()) {
        if (ec->set_speed(1, 70 + (i++ % 20)) != 0)
            break;
        std::this_thread::sleep_for(20ms);
    }
    check(ec->unresponsive() && ec->fault_kind() == cfc::EcFault::VerifyMismatch,
          "continuous accepted but ignored writes cannot starve verification");
    ec.reset();
    FakeWmiIo::current() = nullptr;
}

void test_timed_wmi_grouped_writes() {
    FakeWmiIo fake;
    FakeWmiIo::current() = &fake;
    auto ec = cfc::make_timed_ec(cfc::make_wmi_ec_with_io(fake_wmi_io(), {}));
    std::string err;
    check(ec->init(&err), "timed WMI group: init succeeds");
    std::atomic<int> ready{0};
    std::atomic<bool> go{false};
    std::atomic<int> first{-1}, second{-1};
    std::thread a([&] {
        ++ready;
        while (!go.load()) std::this_thread::yield();
        first.store(ec->set_speed(1, 60));
    });
    std::thread b([&] {
        ++ready;
        while (!go.load()) std::this_thread::yield();
        second.store(ec->set_speed(2, 70));
    });
    while (ready.load() != 2) std::this_thread::yield();
    go.store(true);
    a.join();
    b.join();
    check(first.load() == 0 && second.load() == 0 &&
              fake.set_duty_calls.load() == 1 &&
              fake.report_of(1) == 60 * 255 / 100 && fake.report_of(2) == 70 * 255 / 100,
          "timed WMI group: two simultaneous requests produce one group write");
    ec.reset();
    FakeWmiIo::current() = nullptr;
}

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

// ---- P0-1: set_auto hand-back confirmation must survive retries -----------
//
// Before: the first unconfirmed set_auto still cleared manual_touched_ and
// duty_, so the Engine's second attempt took the "never touched" fast path and
// returned 0 without any readback. Every retry below must stay
// kEcAutoUnconfirmed until a fresh readback really leaves the manual duty.
void test_wmi_set_auto_retry_never_reports_unconfirmed_as_success() {
    cfc::WmiEcTiming timing;
    timing.apply_delay = 60ms;
    timing.retry_delay = 50ms;
    timing.set_auto_budget = 120ms;
    timing.set_auto_poll = 10ms;
    timing.coalesce_window = 2ms;

    {
        FakeWmiIo fake;
        fake.ignore_set_auto = true; // BIOS accepts but readback stays manual
        FakeWmiIo::current() = &fake;
        auto ec = cfc::make_wmi_ec_with_io(fake_wmi_io(), timing);
        std::string err;
        check(ec->init(&err) && ec->set_speed(1, 80) == 0,
              "wmi set_auto retry: fake backend opens and takes manual duty");
        const int manual_duty = 80 * 255 / 100;
        const int first = ec->set_auto(1);
        const int second = ec->set_auto(1);
        const int third = ec->set_auto(1);
        check(first == cfc::kEcAutoUnconfirmed && second == cfc::kEcAutoUnconfirmed &&
                  third == cfc::kEcAutoUnconfirmed &&
                  ec->auto_hand_back_state(1) == cfc::AutoHandBackState::Unconfirmed,
              "P0-1: repeated unconfirmed set_auto calls all return kEcAutoUnconfirmed (never 0)");
        check(fake.auto_calls.load() == 3 && (fake.auto_mask.load() & 0x1u) != 0,
              "P0-1: every retry re-sends the BIOS set_auto command for the fan");
        check(ec->set_speed(1, 60) == -1 && fake.report_of(1) == manual_duty,
              "P0-1: a pending hand-back still rejects manual set_speed writes");
        std::this_thread::sleep_for(220ms);
        check(!ec->unresponsive() && ec->fault_kind() == cfc::EcFault::None,
              "P0-1: a pending hand-back never trips the watchdog into a write-mismatch latch");
        ec.reset();
    }

    {
        FakeWmiIo fake;
        fake.ignore_set_auto = true;
        FakeWmiIo::current() = &fake;
        auto ec = cfc::make_wmi_ec_with_io(fake_wmi_io(), timing);
        std::string err;
        check(ec->init(&err) && ec->set_speed(2, 60) == 0,
              "wmi set_auto confirm: fake backend opens and takes manual duty");
        check(ec->set_auto(2) == cfc::kEcAutoUnconfirmed,
              "wmi set_auto confirm: first call stays unconfirmed while readback is stale");
        {
            std::lock_guard lock(fake.mu);
            fake.ignore_set_auto = false;
            fake.auto_value[1] = 15;
            fake.auto_switch_after_reads = 4; // 4th readback shows the auto value
        }
        const int inferred = ec->set_auto(2);
        const int afterwards = ec->set_auto(2);
        check(inferred == cfc::kEcAutoInferred && afterwards == cfc::kEcAutoInferred &&
                  ec->auto_hand_back_state(2) == cfc::AutoHandBackState::InferredByDuty,
              "wmi set_auto infer: duty movement without a direct state field is only inferred, never confirmed");
        check(ec->set_speed(2, 40) == -1,
              "wmi set_auto infer: inferred hand-back keeps the manual-write protection (pending)");
        ec.reset();
    }

    {
        FakeWmiIo fake;
        fake.ignore_set_auto = true;
        FakeWmiIo::current() = &fake;
        auto ec = cfc::make_wmi_ec_with_io(fake_wmi_io(), timing);
        std::string err;
        check(ec->init(&err) && ec->set_speed(1, 80) == 0,
              "wmi set_auto timeout: fake backend takes manual duty");
        fake.timeout_latch.store(true);
        const int r1 = ec->set_auto(1);
        const int r2 = ec->set_auto(1);
        check(r1 == -1 && r2 == -1 && ec->fault_kind() == cfc::EcFault::Timeout,
              "wmi set_auto timeout: persistent unresponsive returns -1 on every retry, never 0");
        fake.timeout_latch.store(false);
        check(ec->set_auto(1) == cfc::kEcAutoUnconfirmed,
              "wmi set_auto timeout: after recovery the still-unconfirmed hand-back stays -3 until confirmed");
        ec.reset();
    }

    {
        // Dual-fan partial hand-back: fan 2 confirms auto, fan 1 stays
        // unconfirmed. Fan 2's success must not clear fan 1's pending baseline,
        // and the pending fan 1 retry must re-send set_auto and confirm afresh.
        FakeWmiIo fake;
        fake.ignore_set_auto_mask = 0x1u; // fan 1 readback stays manual
        FakeWmiIo::current() = &fake;
        auto ec = cfc::make_wmi_ec_with_io(fake_wmi_io(), timing);
        std::string err;
        check(ec->init(&err) && ec->set_speed(1, 80) == 0 && ec->set_speed(2, 60) == 0,
              "wmi set_auto partial: both fans enter manual duty");
        const int manual1 = fake.report_of(1);
        const int r1 = ec->set_auto(1);
        const int r2 = ec->set_auto(2);
        check(r1 == cfc::kEcAutoUnconfirmed && r2 == cfc::kEcAutoInferred &&
                  ec->auto_hand_back_state(1) == cfc::AutoHandBackState::Unconfirmed &&
                  ec->auto_hand_back_state(2) == cfc::AutoHandBackState::InferredByDuty,
              "P0-1 partial: fan 1 stays unconfirmed while fan 2 is only inferred from duty change");
        check(fake.auto_fan_calls[0].load() == 1 && fake.auto_fan_calls[1].load() == 1 &&
                  (fake.auto_mask.load() & 0x3u) == 0x3u,
              "P0-1 partial: each fan sends its own set_auto bit");
        check(ec->set_speed(1, 50) == -1 && ec->set_speed(2, 50) == -1 &&
                  fake.report_of(1) == manual1,
              "P0-1 partial: a mixed confirmed/pending hand-off rejects 0x68 writes for both fans");
        {
            std::lock_guard lock(fake.mu);
            fake.ignore_set_auto_mask = 0;
        }
        const int retry1 = ec->set_auto(1);
        check(retry1 == cfc::kEcAutoInferred && fake.auto_fan_calls[0].load() == 2 &&
                  fake.auto_fan_calls[1].load() == 1,
              "P0-1 partial: retrying only fan 1 re-sends set_auto and reports inferred without confirming or touching fan 2");
        check(ec->set_speed(1, 50) == -1 && ec->set_speed(2, 50) == -1,
              "P0-1 partial: without direct confirmation, manual 0x68 writes stay rejected");
        ec.reset();
    }
    FakeWmiIo::current() = nullptr;
}

void test_wmi_set_auto_normal_paths_are_unchanged() {
    std::string err;
    {
        FakeWmiIo fake;
        FakeWmiIo::current() = &fake;
        auto ec = cfc::make_wmi_ec_with_io(fake_wmi_io(), {30ms, 20ms});
        check(ec->init(&err) && ec->set_auto(1) == 0,
              "wmi set_auto normal: a fan never driven manually returns 0 immediately");
        ec.reset();
    }
    {
        FakeWmiIo fake;
        FakeWmiIo::current() = &fake;
        auto ec = cfc::make_wmi_ec_with_io(fake_wmi_io(), {30ms, 20ms});
        check(ec->init(&err) && ec->set_speed(1, 80) == 0,
              "wmi set_auto infer: manual duty written");
        const int first = ec->set_auto(1);
        const int second = ec->set_auto(1);
        check(first == cfc::kEcAutoInferred && second == cfc::kEcAutoInferred &&
                  ec->auto_hand_back_state(1) == cfc::AutoHandBackState::InferredByDuty &&
                  ec->set_speed(1, 60) == -1,
              "wmi set_auto normal: duty movement without a direct field is only inferred, never 0; manual writes stay rejected");
        ec.reset();
    }
    {
        FakeWmiIo fake;
        FakeWmiIo::current() = &fake;
        auto ec = cfc::make_wmi_ec_with_io(fake_wmi_io(), {30ms, 20ms});
        check(ec->init(&err) && ec->set_speed(1, 80) == 0, "wmi set_auto reject: manual duty written");
        fake.timeout_latch.store(true); // wmi::set_auto returns false while unresponsive
        const int rejected = ec->set_auto(1);
        fake.timeout_latch.store(false);
        check(rejected == -1 && ec->set_speed(1, 70) == 0,
              "wmi set_auto reject: set_auto failure returns -1 without entering pending/success state");
        ec.reset();
    }
    FakeWmiIo::current() = nullptr;
}

void test_wmi_set_auto_direct_mode_field_and_conservative_states() {
    cfc::WmiEcTiming timing;
    timing.apply_delay = 20ms;
    timing.set_auto_budget = 120ms;
    timing.set_auto_poll = 10ms;
    timing.coalesce_window = 2ms;
    std::string err;

    {
        // A real Auto/Manual field confirms Auto even when duty never moved
        // and the duty-based heuristic would have no evidence at all.
        FakeWmiIo fake;
        fake.ignore_set_auto = true; // duty readback stays at the manual value
        fake.direct_auto_mode[0] = 1;
        FakeWmiIo::current() = &fake;
        auto ec = cfc::make_wmi_ec_with_io(fake_wmi_io_with_direct_mode(), timing);
        check(ec->init(&err) && ec->set_speed(1, 80) == 0,
              "wmi direct: fake backend opens and takes manual duty");
        const int rc = ec->set_auto(1);
        check(rc == 0 && ec->auto_hand_back_state(1) == cfc::AutoHandBackState::DirectConfirmed,
              "wmi direct: Auto state field returning 1 directly confirms hand-back despite unchanged duty");
        check(ec->set_speed(1, 50) == -1,
              "wmi direct: a directly confirmed auto hand-back still refuses manual duty writes");
        ec.reset();
    }

    {
        // Direct field says Manual while duty happens to move: duty movement
        // must not override the direct field (never reported as confirmed).
        FakeWmiIo fake;
        fake.auto_value[0] = 15;
        fake.direct_auto_mode[0] = 0;
        FakeWmiIo::current() = &fake;
        auto ec = cfc::make_wmi_ec_with_io(fake_wmi_io_with_direct_mode(), timing);
        check(ec->init(&err) && ec->set_speed(1, 80) == 0,
              "wmi direct manual: backend opens and takes manual duty");
        const int rc = ec->set_auto(1);
        check(rc == cfc::kEcAutoUnconfirmed &&
                  ec->auto_hand_back_state(1) == cfc::AutoHandBackState::Unconfirmed &&
                  fake.report_of(1) == 15 && ec->set_speed(1, 50) == -1,
              "wmi direct manual: direct Manual=0 wins over duty movement; hand-back stays unconfirmed with protection");
        ec.reset();
    }

    {
        // Direct field present but unknown (-1), duty moved: still only
        // indirect evidence, never DirectConfirmed.
        FakeWmiIo fake;
        fake.auto_value[0] = 15;
        fake.direct_auto_mode[0] = -1;
        FakeWmiIo::current() = &fake;
        auto ec = cfc::make_wmi_ec_with_io(fake_wmi_io_with_direct_mode(), timing);
        check(ec->init(&err) && ec->set_speed(1, 80) == 0,
              "wmi direct unknown: backend opens and takes manual duty");
        const int rc = ec->set_auto(1);
        check(rc == cfc::kEcAutoInferred &&
                  ec->auto_hand_back_state(1) == cfc::AutoHandBackState::InferredByDuty &&
                  ec->set_speed(1, 50) == -1,
              "wmi direct unknown: duty movement with an unavailable field is inferred only; pending protection kept");
        ec.reset();
    }

    {
        // No direct field, command accepted, duty stays close to manual:
        // unconfirmed with explicit state; retries stay unconfirmed; once the
        // direct field (test seam) reports Auto, the next retry confirms.
        FakeWmiIo fake;
        fake.ignore_set_auto = true;
        FakeWmiIo::current() = &fake;
        auto ec = cfc::make_wmi_ec_with_io(fake_wmi_io_with_direct_mode(), timing);
        check(ec->init(&err) && ec->set_speed(1, 80) == 0,
              "wmi retry direct: backend opens and takes manual duty");
        {
            std::lock_guard lock(fake.mu);
            fake.direct_auto_mode[0] = 0;
        }
        const int r1 = ec->set_auto(1);
        const int r2 = ec->set_auto(1);
        check(r1 == cfc::kEcAutoUnconfirmed && r2 == cfc::kEcAutoUnconfirmed &&
                  ec->auto_hand_back_state(1) == cfc::AutoHandBackState::Unconfirmed,
              "wmi retry direct: repeated retries stay unconfirmed while the direct field reports Manual");
        {
            std::lock_guard lock(fake.mu);
            fake.direct_auto_mode[0] = 1;
        }
        const int confirmed = ec->set_auto(1);
        check(confirmed == 0 &&
                  ec->auto_hand_back_state(1) == cfc::AutoHandBackState::DirectConfirmed,
              "wmi retry direct: a later retry is directly confirmed once the field reports Auto");
        ec.reset();
        FakeWmiIo::current() = nullptr;
    }
}

// ---- P1-1: native WMI timeouts must be classified as Timeout ---------------

void test_wmi_timeout_is_classified_as_timeout_not_readback_failure() {
    cfc::WmiEcTiming timing;
    timing.apply_delay = 100ms;
    timing.retry_delay = 500ms;
    timing.set_auto_budget = 120ms;
    timing.set_auto_poll = 10ms;
    timing.coalesce_window = 2ms;
    std::string err;

    {
        FakeWmiIo fake;
        FakeWmiIo::current() = &fake;
        auto ec = cfc::make_wmi_ec_with_io(fake_wmi_io(), timing);
        check(ec->init(&err) && ec->set_speed(1, 80) == 0,
              "wmi timeout readback: write accepted before the timeout");
        const auto t0 = Clock::now();
        fake.timeout_latch.store(true);
        const bool latched = wait_until([&] { return ec->unresponsive(); }, 900ms);
        const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - t0);
        check(latched && ec->fault_kind() == cfc::EcFault::Timeout &&
                  elapsed < std::chrono::milliseconds(400),
              "P1-1: duty readback timeout latches as Timeout at once, not ReadbackFailed after retries");
        fake.timeout_latch.store(false);
        check(!ec->unresponsive() && ec->fault_kind() == cfc::EcFault::None,
              "P1-1: after the underlying timeout recovers the timeout fault state clears");
        check(ec->set_speed(1, 70) == 0,
              "P1-1: manual control resumes after a recovered timeout");
        ec.reset();
    }
    {
        FakeWmiIo fake;
        FakeWmiIo::current() = &fake;
        auto ec = cfc::make_wmi_ec_with_io(fake_wmi_io(), timing);
        check(ec->init(&err), "wmi timeout write: fake backend opens");
        fake.timeout_latch.store(true);
        check(ec->set_speed(1, 80) == -1 && ec->fault_kind() == cfc::EcFault::Timeout,
              "P1-1: set_duty timeout latches as Timeout, not WriteFailed");
        fake.timeout_latch.store(false);
        check(!ec->unresponsive() && ec->fault_kind() == cfc::EcFault::None &&
                  ec->set_speed(1, 60) == 0,
              "P1-1: write-timeout latch also clears when the WMI session recovers");
        ec.reset();
    }
    {
        FakeWmiIo fake;
        fake.ignore_writes = true;
        FakeWmiIo::current() = &fake;
        auto ec = cfc::make_wmi_ec_with_io(fake_wmi_io(), timing);
        check(ec->init(&err) && ec->set_speed(1, 80) == 0,
              "wmi timeout priority: manual write accepted by fake BIOS");
        const bool latched = wait_until([&] { return ec->unresponsive(); }, 1500ms);
        check(latched && ec->fault_kind() == cfc::EcFault::VerifyMismatch,
              "wmi timeout priority: soft VerifyMismatch latch is established first");
        fake.timeout_latch.store(true);
        check(ec->fault_kind() == cfc::EcFault::Timeout,
              "P1-1: an underlying native timeout takes priority over an existing soft latch");
        fake.timeout_latch.store(false);
        check(ec->fault_kind() == cfc::EcFault::VerifyMismatch && ec->unresponsive(),
              "P1-1: after timeout recovery the earlier soft latch reason is still reported");
        ec.reset();
    }
    {
        FakeWmiIo fake;
        fake.timeout_latch.store(true);
        FakeWmiIo::current() = &fake;
        auto ec = cfc::make_wmi_ec_with_io(fake_wmi_io(), timing);
        const bool opened = ec->init(&err);
        check(!opened && err.find("超时") != std::string::npos &&
                  ec->fault_kind() == cfc::EcFault::Timeout,
              "P1-1: an init timeout is reported as timeout, not as a missing WMBB method");
        ec.reset();
    }
    FakeWmiIo::current() = nullptr;
}

// ---- P2-2: dual-fan whole-group WMI writes are coalesced -------------------

void test_wmi_dual_fan_group_writes_are_coalesced() {
    std::string err;
    {
        FakeWmiIo fake;
        FakeWmiIo::current() = &fake;
        cfc::WmiEcTiming timing;
        timing.apply_delay = 400ms;
        timing.retry_delay = 100ms;
        timing.coalesce_window = 2ms;
        auto ec = cfc::make_wmi_ec_with_io(fake_wmi_io(), timing);
        check(ec->init(&err) && ec->set_speed(1, 80) == 0,
              "wmi coalesce: single-fan change accepted");
        check(fake.set_duty_calls.load() == 1 && fake.last_written[0] == 80 * 255 / 100 &&
                  fake.last_written[1] == 40,
              "P2-2: a single-fan write keeps the other fan's latest duty");
        ec.reset();
    }
    {
        FakeWmiIo fake;
        FakeWmiIo::current() = &fake;
        cfc::WmiEcTiming timing;
        timing.apply_delay = 400ms;
        timing.retry_delay = 100ms;
        timing.coalesce_window = 40ms;
        auto ec = cfc::make_wmi_ec_with_io(fake_wmi_io(), timing);
        check(ec->init(&err), "wmi coalesce: fake backend opens for dual-fan batch");
        std::atomic<bool> go{false};
        std::atomic<int> r1{-99}, r2{-99};
        std::thread t1([&] {
            while (!go.load())
                std::this_thread::yield();
            r1.store(ec->set_speed(1, 80));
        });
        std::thread t2([&] {
            while (!go.load())
                std::this_thread::yield();
            r2.store(ec->set_speed(2, 30));
        });
        go.store(true);
        t1.join();
        t2.join();
        check(r1.load() == 0 && r2.load() == 0 && fake.set_duty_calls.load() == 1,
              "P2-2: simultaneous dual-fan updates issue one 0x68 whole-group write");
        std::printf("[perf] wmi_dual_fan_simultaneous fan_set_speed_calls=2 set_duty_calls=%d\n",
                    fake.set_duty_calls.load());
        check(fake.last_written[0] == 80 * 255 / 100 && fake.last_written[1] == 30 * 255 / 100,
              "P2-2: the coalesced group write carries both fans' latest duties");
        ec.reset();
    }
    {
        FakeWmiIo fake;
        FakeWmiIo::current() = &fake;
        cfc::WmiEcTiming timing;
        timing.apply_delay = 2000ms;
        timing.retry_delay = 100ms;
        timing.coalesce_window = 30ms;
        auto ec = cfc::make_wmi_ec_with_io(fake_wmi_io(), timing);
        check(ec->init(&err), "wmi coalesce: fake backend opens for repeated batches");
        bool all_ok = true;
        for (int round = 1; round <= 10; ++round) {
            const int p1 = 30 + round * 5;
            const int p2 = 90 - round * 4;
            std::atomic<bool> go{false};
            std::atomic<int> a{-99}, b{-99};
            std::thread t1([&] {
                while (!go.load())
                    std::this_thread::yield();
                a.store(ec->set_speed(1, p1));
            });
            std::thread t2([&] {
                while (!go.load())
                    std::this_thread::yield();
                b.store(ec->set_speed(2, p2));
            });
            go.store(true);
            t1.join();
            t2.join();
            if (a.load() != 0 || b.load() != 0) {
                all_ok = false;
                break;
            }
            std::lock_guard lock(fake.mu);
            if (fake.last_written[0] != p1 * 255 / 100 || fake.last_written[1] != p2 * 255 / 100) {
                all_ok = false;
                break;
            }
        }
        std::this_thread::sleep_for(150ms);
        std::printf("[perf] wmi_coalesce rounds=10 fan_set_speed_calls=20 set_duty_calls=%d\n",
                    fake.set_duty_calls.load());
        check(all_ok && !ec->unresponsive() && ec->fault_kind() == cfc::EcFault::None,
              "P2-2: repeated concurrent updates never lose a fan value or trip the watchdog");
        check(fake.set_duty_calls.load() <= 20,
              "P2-2: coalescing keeps whole-group WMI writes at or below one per round");
        ec.reset();
    }
    FakeWmiIo::current() = nullptr;
}

// P2-2 at Control level: both fan loops ramp concurrently through the WMI
// backend. Coalescing must not merge away a ramp step, skip a fan or break the
// slew limit; simultaneous steps should still share one whole-group write.
void test_wmi_coalescing_preserves_control_ramp_limits() {
    FakeWmiIo fake;
    {
        std::lock_guard lock(fake.mu);
        fake.report[0] = fake.report[1] = 20 * 255 / 100;
        fake.last_written[0] = fake.last_written[1] = 20 * 255 / 100;
    }
    FakeWmiIo::current() = &fake;
    cfc::WmiEcTiming timing;
    timing.apply_delay = 0ms;
    timing.retry_delay = 50ms;
    timing.coalesce_window = 70ms;
    auto ec = cfc::make_wmi_ec_with_io(fake_wmi_io(), timing);
    std::string err;
    check(ec && ec->init(&err), "P2-2 control ramp: WMI backend opens");

    const auto cfg = make_config(200);
    auto curves = cfc::default_curves();
    curves.interval_sec = 1;
    curves.transition_c = 0;
    curves.up_confirm_sec = 0; // exercise the raw slew ramp after the temp step
    curves.rate_limit = true;
    curves.up_rate = 100;
    curves.down_rate = 100;
    curves.tick_ms = 100;
    curves.show_rpm = false;
    curves.show_power = false;
    curves.cpu.points = {{0, 20}, {20, 20}, {90, 80}, {100, 80}};
    curves.gpu.points = curves.cpu.points;

    FakeSensors sensors;
    sensors.cpu_temp = 20;
    cfc::Control control(cfg, *ec, sensors, &curves);
    check(control.probe(&err), "P2-2 control ramp: probe succeeds");
    control.start(true);
    const bool initial = wait_until(
        [&] {
            const auto snap = control.snapshot();
            return snap.fans[0].temp == 20 && snap.fans[0].speed == 20 &&
                   snap.fans[1].speed == 20;
        },
        2000ms);
    check(initial, "P2-2 control ramp: cold start takes over at the initial 20% curve target");
    sensors.cpu_temp = 90;
    const bool reached = wait_until(
        [&] {
            const auto snap = control.snapshot();
            return snap.fans[0].speed == 80 && snap.fans[1].speed == 80;
        },
        4500ms);
    check(reached, "P2-2 control ramp: both fans reach the same curve target through coalesced writes");
    control.stop();

    std::vector<FakeWmiIo::WriteRecord> writes;
    {
        std::lock_guard lock(fake.mu);
        writes = fake.writes;
    }
    const bool paired_writes = [&] {
        bool paired = false;
        for (std::size_t i = 1; i < writes.size(); ++i) {
            if (writes[i].d1 != writes[i - 1].d1 && writes[i].d2 != writes[i - 1].d2)
                paired = true;
        }
        return paired;
    }();
    bool slew_ok = true;
    int f1_changes = 0;
    int f2_changes = 0;
    for (std::size_t i = 1; i < writes.size(); ++i) {
        const int d1 = writes[i].d1 - writes[i - 1].d1;
        const int d2 = writes[i].d2 - writes[i - 1].d2;
        if (d1 < 0 || d2 < 0)
            slew_ok = false;
        // up_rate 100 %/s on a 100 ms tick: a single step is ~10-20 % of full
        // scale (scheduling + coalesce wait adds to dt). A jump of > 30 % (77
        // raw) would mean a merged write bypassed the slew limiter.
        if (d1 > 77 || d2 > 77)
            slew_ok = false;
        if (d1 != 0)
            ++f1_changes;
        if (d2 != 0)
            ++f2_changes;
    }
    check(slew_ok && f1_changes >= 3 && f2_changes >= 3,
          "P2-2 control ramp: every fan moves in multiple slew-limited steps, no jump or backward step");
    std::printf("[perf] wmi_control_ramp group_writes=%zu fan1_changes=%d fan2_changes=%d "
                "paired_writes=%d\n",
                writes.size(), f1_changes, f2_changes, paired_writes ? 1 : 0);
    check(paired_writes && static_cast<int>(writes.size()) < f1_changes + f2_changes,
          "P2-2 control ramp: simultaneous dual-fan ramp steps are coalesced into shared group writes");
    check(!ec->unresponsive() && ec->fault_kind() == cfc::EcFault::None,
          "P2-2 control ramp: coalescing never trips the WMI watchdog or fault latch");
    ec.reset();
    FakeWmiIo::current() = nullptr;
}

// A backend whose set_auto is accepted by the BIOS but never confirmed by the
// duty readback: every attempt returns kEcAutoUnconfirmed.
class UnconfirmedAutoEc final : public cfc::IEc {
public:
    bool init(std::string*) override { return true; }
    int set_speed(int, int) override {
        ++speed_writes;
        return 0;
    }
    int set_auto(int) override {
        ++auto_calls;
        return cfc::kEcAutoUnconfirmed;
    }
    bool read_rpms(int* fan1_rpm, int* fan2_rpm) override {
        if (!fan1_rpm || !fan2_rpm)
            return false;
        *fan1_rpm = 1000;
        *fan2_rpm = 1100;
        return true;
    }
    const char* backend() const override { return "unconfirmed-auto-fake"; }
    std::atomic<int> speed_writes{0};
    std::atomic<int> auto_calls{0};
};

void test_unconfirmed_auto_is_reported_and_never_a_hard_failure() {
    // Engine level: 3 unconfirmed hand-back attempts per fan -> Unconfirmed,
    // not a short silent success and not a hard failure.
    {
        const auto base =
            std::filesystem::temp_directory_path() / "cfc_control_tests" / "engine_unconfirmed";
        std::error_code ec;
        std::filesystem::remove_all(base, ec);
        std::filesystem::create_directories(base, ec);
        const std::string config_path = (base / "config.toml").string();
        auto curves = cfc::default_curves();
        curves.interval_sec = 1;
        curves.show_rpm = false;
        curves.show_power = false;
        check(cfc::save_curves((base / "curve.toml").string(), curves),
              "auto unconfirmed fixture writes curve.toml");

        auto fake_ec = std::make_shared<UnconfirmedAutoEc>();
        auto fake_sensors = std::make_shared<EngineFakeSensors>();
        cfc::set_backend_factories(
            [fake_ec](const std::string&) -> std::shared_ptr<cfc::IEc> { return fake_ec; },
            [fake_sensors](const std::string&, const std::string&)
                -> std::shared_ptr<cfc::ISensors> { return fake_sensors; });
        cfc::Engine engine;
        std::string err;
        const bool started = engine.start(config_path, &err);
        engine.stop();
        check(started && engine.auto_restore_unconfirmed() && !engine.auto_restore_failed() &&
                  fake_ec->auto_calls.load() == 6,
              "P0-1 engine: unconfirmed set_auto after 3 retries per fan is reported Unconfirmed, "
              "never Failed and never confirmed success");
        cfc::set_backend_factories({}, {});
        std::filesystem::remove_all(base, ec);
    }
    // Control level: a sensor fault hand-back that is never confirmed must be
    // visible as auto_restore_failed instead of a claimed EC-auto recovery.
    {
        const auto cfg = make_config(200);
        auto curves = cfc::default_curves();
        curves.interval_sec = 1;
        curves.show_rpm = false;
        curves.show_power = false;
        UnconfirmedAutoEc ec;
        FakeSensors sensors;
        sensors.cpu_temp = 70;
        cfc::Control control(cfg, ec, sensors, &curves);
        std::string err;
        check(control.probe(&err), "P0-1 control: probe succeeds");
        control.start(true);
        const bool sampled =
            wait_until([&] { return control.snapshot().fans[0].temp == 70; }, 1200ms);
        sensors.cpu_temp_fail = true;
        const bool faulted =
            wait_until([&] { return control.snapshot().cpu_temp_fault; }, 6000ms);
        const bool reported =
            wait_until([&] { return control.snapshot().auto_restore_failed; }, 1500ms);
        check(sampled && faulted && reported && ec.auto_calls.load() >= 6,
              "P0-1 control: sensor-fault hand-back retries each fan 3 times and flags "
              "auto_restore_failed instead of claiming EC auto was restored");
        control.stop();
    }
}

class InferredAutoEc final : public cfc::IEc {
public:
    bool init(std::string*) override { return true; }
    int set_speed(int, int) override { return 0; }
    int set_auto(int) override {
        ++auto_calls;
        return cfc::kEcAutoInferred;
    }
    bool read_rpms(int* fan1_rpm, int* fan2_rpm) override {
        if (!fan1_rpm || !fan2_rpm)
            return false;
        *fan1_rpm = 1000;
        *fan2_rpm = 1100;
        return true;
    }
    cfc::AutoHandBackState auto_hand_back_state(int) const override {
        return cfc::AutoHandBackState::InferredByDuty;
    }
    const char* backend() const override { return "inferred-auto-fake"; }
    std::atomic<int> auto_calls{0};
};

void test_inferred_auto_is_not_retried_or_claimed_confirmed() {
    const auto base =
        std::filesystem::temp_directory_path() / "cfc_control_tests" / "engine_inferred";
    std::error_code ec;
    std::filesystem::remove_all(base, ec);
    std::filesystem::create_directories(base, ec);
    const std::string config_path = (base / "config.toml").string();
    auto curves = cfc::default_curves();
    curves.interval_sec = 1;
    curves.show_rpm = false;
    curves.show_power = false;
    check(cfc::save_curves((base / "curve.toml").string(), curves),
          "auto inferred fixture writes curve.toml");
    auto fake_ec = std::make_shared<InferredAutoEc>();
    auto fake_sensors = std::make_shared<EngineFakeSensors>();
    cfc::set_backend_factories(
        [fake_ec](const std::string&) -> std::shared_ptr<cfc::IEc> { return fake_ec; },
        [fake_sensors](const std::string&, const std::string&)
            -> std::shared_ptr<cfc::ISensors> { return fake_sensors; });
    cfc::Engine engine;
    std::string err;
    const bool started = engine.start(config_path, &err);
    engine.stop();
    check(started && engine.auto_restore_unconfirmed() && !engine.auto_restore_failed() &&
              fake_ec->auto_calls.load() == 2,
          "P0-1 inferred: duty-only hand-back is reported Unconfirmed but not retried (one call per fan)");
    cfc::set_backend_factories({}, {});
    std::filesystem::remove_all(base, ec);
}

// ---- P1-4: DCHU FanMode hand-off / rollback state machine ------------------

struct FakeDchuStore {
    unsigned char mode[64] = {2, 0, 0, 1}; // firmware "Auto"-style original mode
    int set_calls = 0;
    int get_calls = 0;
    bool get_returns_zero = false;
    bool get_returns_custom = false; // write lands, but readback still shows Custom
    bool set_ignored = false; // Set returns success but the store is unchanged
    std::vector<unsigned char> last_set;

    cfc::DchuFanMode::Io io() {
        cfc::DchuFanMode::Io i;
        i.set = [this](unsigned char* d, int n) {
            ++set_calls;
            last_set.assign(d, d + n);
            if (set_ignored)
                return 1; // accepted method id, but EC stayed in original mode
            std::memcpy(mode, d, static_cast<std::size_t>(n));
            return 1;
        };
        i.get = [this](unsigned char* out) {
            ++get_calls;
            if (get_returns_zero)
                return 0;
            std::memcpy(out, mode, 4);
            if (get_returns_custom)
                out[0] = 6;
            return 1;
        };
        return i;
    }
};

void test_dchu_fan_mode_handoff_state_machine() {
    {
        // Getter missing: Custom must never be entered, no dangerous write.
        FakeDchuStore store;
        cfc::DchuFanMode::Io io;
        io.set = [&](unsigned char*, int) {
            ++store.set_calls;
            return 1;
        };
        cfc::DchuFanMode mode(io);
        check(!mode.capture_original() && !mode.original_saved() &&
                  mode.last_error().find("GetDCHU") != std::string::npos,
              "P1-4: missing GetDCHU_Data_Buffer cannot capture the original FanMode");
        const auto res = mode.enter_custom();
        check(res == cfc::DchuFanMode::EnterResult::NotAllowed && store.set_calls == 0 &&
                  !mode.write_attempted(),
              "P1-4: without a saved original mode Custom is never entered");
        check(!mode.restore_original() && !mode.restored() &&
                  mode.last_error().find("未捕获") != std::string::npos && store.set_calls == 0,
              "P1-4: restore without a saved mode fails loudly and writes nothing");
    }
    {
        // Get returns 0: same refusal.
        FakeDchuStore store;
        store.get_returns_zero = true;
        cfc::DchuFanMode mode(store.io());
        check(!mode.capture_original() && !mode.original_saved(),
              "P1-4: GetDCHU_Data_Buffer returning 0 means the original mode is unknown");
        check(mode.enter_custom() == cfc::DchuFanMode::EnterResult::NotAllowed &&
                  store.set_calls == 0,
              "P1-4: read failure also blocks the Custom switch");
    }
    {
        // Normal takeover and restore: distinct state flags, restore verified.
        FakeDchuStore store;
        cfc::DchuFanMode mode(store.io());
        check(mode.capture_original() && mode.original_saved() && !mode.write_attempted() &&
                  mode.saved_mode()[0] == 2,
              "P1-4: original FanMode is captured before takeover");
        check(mode.enter_custom() == cfc::DchuFanMode::EnterResult::Confirmed &&
                  store.mode[0] == 6 && mode.custom_confirmed() && mode.write_attempted() &&
                  mode.needs_restore() && !mode.restored(),
              "P1-4: Custom write is confirmed by readback and tracked separately from 'saved'");
        const int sets_after_enter = store.set_calls;
        check(mode.restore_original() && store.mode[0] == 2 && mode.restored() &&
                  !mode.custom_confirmed() && !mode.needs_restore(),
              "P1-4: normal restore writes the captured original mode and verifies the readback");
        check(store.set_calls == sets_after_enter + 1 && mode.restore_original() &&
                  store.set_calls == sets_after_enter + 1,
              "P1-4: a repeated restore after a confirmed restore issues no extra write");
    }
    {
        // Custom write issued but readback still shows the old mode: the
        // attempted flag must force a rollback with the saved mode.
        FakeDchuStore store;
        store.set_ignored = true;
        cfc::DchuFanMode mode(store.io());
        check(mode.capture_original(), "P1-4 rollback: original FanMode captured");
        const auto res = mode.enter_custom();
        check(res == cfc::DchuFanMode::EnterResult::ReadbackFailed && mode.write_attempted() &&
                  mode.needs_restore() && !mode.custom_confirmed() && !mode.restored() &&
                  mode.last_error().find("not confirmed") != std::string::npos,
              "P1-4: a failed Custom readback still records the attempted write and needs restore");
        store.set_ignored = false;
        check(mode.restore_on_release() && store.last_set.size() == 4 &&
                  store.last_set[0] == 2 && store.mode[0] == 2 && mode.restored() &&
                  !mode.needs_restore(),
              "P1-4: rollback after a failed Custom readback restores the real saved mode");
        const int sets_after_release = store.set_calls;
        check(mode.restore_on_release() && store.set_calls == sets_after_release,
              "P1-4: repeated release does not repeat the restore write");
    }
    {
        // Restore write/readback fails: flag stays dirty, diagnostics kept,
        // and the release path attempts the dangerous write at most once.
        FakeDchuStore store;
        cfc::DchuFanMode mode(store.io());
        check(mode.capture_original() &&
                  mode.enter_custom() == cfc::DchuFanMode::EnterResult::Confirmed,
              "P1-4 restore-fail: takeover confirmed first");
        store.get_returns_zero = true; // readback cannot confirm the restore
        const bool ok = mode.restore_original();
        check(!ok && !mode.restored() && mode.needs_restore() &&
                  mode.last_error().find("restore failed") != std::string::npos &&
                  mode.last_error().find("want 2,0,0,1") != std::string::npos,
              "P1-4: failed restore write/readback keeps needs_restore and diagnostic detail");
        const int sets_before_release = store.set_calls;
        const bool r1 = mode.restore_on_release();
        const bool r2 = mode.restore_on_release();
        const bool r3 = mode.restore_on_release();
        const bool r4 = mode.restore_on_release();
        const bool r5 = mode.restore_on_release();
        check(!r1 && !r2 && !r3 && !r4 && !r5 &&
                  store.set_calls == sets_before_release + 3 &&
                  mode.release_restore_attempts() == cfc::DchuFanMode::kMaxReleaseRestoreAttempts &&
                  mode.release_restore_exhausted() && !mode.restored() && mode.needs_restore() &&
                  mode.last_error().find("retry limit") != std::string::npos &&
                  mode.last_error().find("may still be in DCHU Custom fan mode") !=
                      std::string::npos,
              "P1-4: failed release restore retries up to the bounded limit, then stops writing and keeps an explicit Custom warning");
    }
}

void test_dchu_fan_mode_release_retries_and_error_states() {
    {
        // First release restore fails (transient write ignored), second succeeds.
        FakeDchuStore store;
        cfc::DchuFanMode mode(store.io());
        check(mode.capture_original() &&
                  mode.enter_custom() == cfc::DchuFanMode::EnterResult::Confirmed,
              "P1-4 retry: takeover confirmed");
        store.set_ignored = true;
        const int sets_before = store.set_calls;
        check(!mode.restore_on_release() && mode.release_restore_attempts() == 1 &&
                  mode.needs_restore() && !mode.restored() && store.mode[0] == 6 &&
                  mode.last_error().find("may still be in DCHU Custom fan mode") !=
                      std::string::npos,
              "P1-4 retry: first failed restore keeps needs_restore and warns Custom may remain");
        store.set_ignored = false;
        check(mode.restore_on_release() && store.mode[0] == 2 && mode.restored() &&
                  !mode.needs_restore() && mode.release_restore_attempts() == 2 &&
                  !mode.release_restore_exhausted() && mode.last_error().empty() &&
                  store.set_calls == sets_before + 2,
              "P1-4 retry: second release attempt restores and verifies the saved mode");
        const int sets_after_success = store.set_calls;
        const int attempts_after_success = mode.release_restore_attempts();
        check(mode.restore_on_release() && mode.restore_on_release() &&
                  store.set_calls == sets_after_success &&
                  mode.release_restore_attempts() == attempts_after_success &&
                  mode.last_error().empty(),
              "P1-4 retry: repeated release calls after success are idempotent no-ops with no error");
    }
    {
        // Write succeeds, but readback still reports Custom: must not report
        // success; a later call retries and succeeds once readback is valid.
        FakeDchuStore store;
        cfc::DchuFanMode mode(store.io());
        check(mode.capture_original() &&
                  mode.enter_custom() == cfc::DchuFanMode::EnterResult::Confirmed,
              "P1-4 readback-custom: takeover confirmed");
        store.get_returns_custom = true;
        check(!mode.restore_on_release() && store.mode[0] == 2 &&
                  mode.release_restore_attempts() == 1 && mode.needs_restore() &&
                  !mode.restored() &&
                  mode.last_error().find("device may still be in DCHU Custom fan mode") !=
                      std::string::npos,
              "P1-4 readback-custom: write accepted but readback Custom is a verified failure");
        store.get_returns_custom = false;
        check(mode.restore_on_release() && mode.restored() && !mode.needs_restore() &&
                  mode.release_restore_attempts() == 2 && mode.last_error().empty(),
              "P1-4 readback-custom: next release retry confirms restored mode");
    }
    {
        // Init/enter failure path: the Custom readback failed after the write
        // was attempted, then the object goes through the release/destructor
        // path and still attempts restore.
        FakeDchuStore store;
        store.set_ignored = true;
        cfc::DchuFanMode mode(store.io());
        check(mode.capture_original(),
              "P1-4 init-fail-release: original mode captured");
        const auto enter = mode.enter_custom();
        check(enter == cfc::DchuFanMode::EnterResult::ReadbackFailed &&
                  mode.write_attempted() && mode.needs_restore() && !mode.restored(),
              "P1-4 init-fail-release: failed Custom readback still marks takeover for rollback");
        store.set_ignored = false;
        bool restored = false;
        for (int i = 0; i < cfc::DchuFanMode::kMaxReleaseRestoreAttempts && !restored; ++i)
            restored = mode.restore_on_release();
        check(restored && store.mode[0] == 2 && mode.restored() && !mode.needs_restore() &&
                  !mode.write_attempted() && mode.last_error().empty(),
              "P1-4 init-fail-release: release path after failed initialization restores original mode");
    }
}

// ---- P1-2: WMI init state machine (retry / close / resource release) -------

struct FakeWmiNative {
    std::mutex mu;
    int load_calls = 0;
    int free_calls = 0;
    int symbol_calls = 0;
    int open_calls = 0;
    int close_calls = 0;
    int exec_calls = 0;
    bool fail_load = false;
    bool miss_exec_symbol = false;
    ULONG open_rc = 0; // ERROR_SUCCESS
    void* live_lib = nullptr;
    void* live_block = nullptr;
    int active_native_calls = 0;
    bool overlap_seen = false;
    bool close_during_exec = false;
    int exec_delay_ms = 0;
    // P1 WMI RPM isolation tests: per-method counters, optional blocking of one
    // method until released, recorded 0x68 duty arguments, and optional duty
    // echo for 0x63/0x64 so a long-lived WmiEc watchdog sees applied duties.
    std::map<ULONG, int> method_calls;
    std::vector<std::uint32_t> duty_args;
    ULONG block_method = 0;
    bool block_entered = false;
    bool block_release = false;
    bool reflect_written_duty = false;
    int written_duty[2] = {40, 40};
    std::condition_variable block_cv;

    static FakeWmiNative*& current() {
        static FakeWmiNative* p = nullptr;
        return p;
    }

    void reset() {
        std::lock_guard lock(mu);
        load_calls = free_calls = symbol_calls = open_calls = close_calls = exec_calls = 0;
        fail_load = miss_exec_symbol = false;
        open_rc = 0;
        live_lib = nullptr;
        live_block = nullptr;
        active_native_calls = 0;
        overlap_seen = false;
        close_during_exec = false;
        exec_delay_ms = 0;
        method_calls.clear();
        duty_args.clear();
        block_method = 0;
        block_entered = false;
        block_release = false;
        reflect_written_duty = false;
        written_duty[0] = written_duty[1] = 40;
    }
};

void fake_wmi_set_block(FakeWmiNative& f, ULONG method) {
    std::lock_guard lock(f.mu);
    f.block_method = method;
    f.block_entered = false;
    f.block_release = false;
}

int fake_wmi_method_calls(FakeWmiNative& f, ULONG method) {
    std::lock_guard lock(f.mu);
    auto it = f.method_calls.find(method);
    return it == f.method_calls.end() ? 0 : it->second;
}

std::vector<std::uint32_t> fake_wmi_duty_args(FakeWmiNative& f) {
    std::lock_guard lock(f.mu);
    return f.duty_args;
}

bool fake_wmi_worker_idle(FakeWmiNative& f) {
    std::lock_guard lock(f.mu);
    return f.active_native_calls == 0;
}

void fake_wmi_release_block(FakeWmiNative& f) {
    {
        std::lock_guard lock(f.mu);
        f.block_release = true;
    }
    f.block_cv.notify_all();
}

// Stable fake handles (never dereferenced).
int g_fake_wmi_lib_token = 1;
int g_fake_wmi_block_token = 2;

template <class Fn>
void* test_fn_to_void(Fn fn) {
    void* p = nullptr;
    static_assert(sizeof(p) == sizeof(fn));
    std::memcpy(&p, &fn, sizeof(p));
    return p;
}

void* fake_wmi_load_library(const wchar_t*) {
    FakeWmiNative* f = FakeWmiNative::current();
    if (!f)
        return nullptr;
    std::lock_guard lock(f->mu);
    ++f->load_calls;
    if (f->fail_load)
        return nullptr;
    f->live_lib = &g_fake_wmi_lib_token;
    return f->live_lib;
}

ULONG WINAPI fake_wmi_open_block(GUID*, ULONG, PVOID* out) {
    FakeWmiNative* f = FakeWmiNative::current();
    if (!f || !out)
        return 5;
    std::lock_guard lock(f->mu);
    ++f->open_calls;
    if (f->active_native_calls != 0)
        f->overlap_seen = true;
    if (f->open_rc != 0)
        return f->open_rc;
    f->live_block = &g_fake_wmi_block_token;
    *out = f->live_block;
    return 0;
}

ULONG WINAPI fake_wmi_exec_method(PVOID, LPCWSTR, ULONG method, ULONG, PVOID in_buf,
                                  PULONG out_size, PVOID out_buf) {
    FakeWmiNative* f = FakeWmiNative::current();
    if (!f)
        return 1;
    std::uint32_t in_arg = 0;
    if (in_buf)
        std::memcpy(&in_arg, in_buf, sizeof(in_arg));
    int delay = 0;
    bool block = false;
    unsigned duty_read = 40;
    {
        std::lock_guard lock(f->mu);
        ++f->exec_calls;
        ++f->method_calls[method];
        if (f->active_native_calls != 0)
            f->overlap_seen = true;
        ++f->active_native_calls;
        delay = f->exec_delay_ms;
        if (method == 0x68) {
            f->duty_args.push_back(in_arg);
            if (f->reflect_written_duty) {
                f->written_duty[0] = static_cast<int>(in_arg & 0xFF);
                f->written_duty[1] = static_cast<int>((in_arg >> 8) & 0xFF);
            }
        } else if (method == 0x69) {
            if (f->reflect_written_duty) {
                // Simulate the EC leaving manual control: firmware auto duty
                // moves away from the last manual duty so a readback can
                // observe an indirect auto hand-back.
                if (in_arg & 0x1)
                    f->written_duty[0] = 40;
                if (in_arg & 0x2)
                    f->written_duty[1] = 40;
            }
        }
        if (f->reflect_written_duty && (method == 0x63 || method == 0x64))
            duty_read = static_cast<unsigned>(f->written_duty[method == 0x63 ? 0 : 1]);
        if (f->block_method == method) {
            f->block_entered = true;
            f->block_cv.notify_all();
            block = true;
        }
    }
    if (block) {
        std::unique_lock lock(f->mu);
        f->block_cv.wait(lock, [&] { return f->block_release; });
    }
    if (delay > 0)
        std::this_thread::sleep_for(std::chrono::milliseconds(delay));
    if (out_buf && out_size) {
        auto* bytes = static_cast<unsigned char*>(out_buf);
        if (method == 0x63 || method == 0x64) {
            const unsigned value = duty_read | (45u << 8) | (45u << 16);
            std::memcpy(bytes, &value, 4);
            *out_size = 4;
        } else if (method == 0x68 || method == 0x69) {
            std::memset(bytes, 0, 4);
            *out_size = 4;
        } else if (method == 0x0C) {
            std::memset(bytes, 0, 16);
            *out_size = 16;
        }
    }
    {
        std::lock_guard lock(f->mu);
        --f->active_native_calls;
    }
    return 0;
}

ULONG WINAPI fake_wmi_close_block(PVOID block) {
    FakeWmiNative* f = FakeWmiNative::current();
    if (!f)
        return 0;
    std::lock_guard lock(f->mu);
    ++f->close_calls;
    if (f->active_native_calls != 0)
        f->close_during_exec = true;
    if (f->live_block == block)
        f->live_block = nullptr;
    return 0;
}

void fake_wmi_free_library(void* lib) {
    FakeWmiNative* f = FakeWmiNative::current();
    if (!f)
        return;
    std::lock_guard lock(f->mu);
    ++f->free_calls;
    if (f->active_native_calls != 0)
        f->close_during_exec = true;
    if (f->live_lib == lib)
        f->live_lib = nullptr;
}

void* fake_wmi_symbol(void* lib, const char* name) {
    FakeWmiNative* f = FakeWmiNative::current();
    if (!f || !lib || !name)
        return nullptr;
    std::lock_guard lock(f->mu);
    ++f->symbol_calls;
    if (f->active_native_calls != 0)
        f->overlap_seen = true;
    if (std::strcmp(name, "WmiOpenBlock") == 0)
        return test_fn_to_void(&fake_wmi_open_block);
    if (std::strcmp(name, "WmiExecuteMethodW") == 0)
        return f->miss_exec_symbol ? nullptr : test_fn_to_void(&fake_wmi_exec_method);
    if (std::strcmp(name, "WmiCloseBlock") == 0)
        return test_fn_to_void(&fake_wmi_close_block);
    return nullptr;
}

void install_fake_wmi_native() {
    cfc::wmi::NativeHooks hooks;
    hooks.load_library = &fake_wmi_load_library;
    hooks.symbol = &fake_wmi_symbol;
    hooks.free_library = &fake_wmi_free_library;
    cfc::wmi::set_native_hooks_for_testing(hooks);
}

void uninstall_fake_wmi_native() {
    cfc::wmi::close();
    cfc::wmi::set_native_hooks_for_testing({});
    FakeWmiNative::current() = nullptr;
}

void test_wmi_init_failure_is_retryable_and_releases_resources() {
    uninstall_fake_wmi_native();
    FakeWmiNative native;
    FakeWmiNative::current() = &native;
    install_fake_wmi_native();
    std::string err;

    // 1) Retryable failure: WmiOpenBlock returns an error after LoadLibrary.
    native.open_rc = 5;
    check(!cfc::wmi::open(&err) && err.find("WmiOpenBlock") != std::string::npos &&
              native.open_calls == 1,
          "P1-2: first WmiOpenBlock failure is reported");
    check(native.free_calls == 1 && native.live_lib == nullptr && native.live_block == nullptr &&
              native.close_calls == 0,
          "P1-2: partial init releases the loaded library after WmiOpenBlock failure");
    // 2) Retry inside the backoff window returns the cached error without
    //    calling WmiOpenBlock again (no high-frequency reinit).
    err.clear();
    check(!cfc::wmi::open(&err) && native.open_calls == 1 &&
              err.find("WmiOpenBlock") != std::string::npos && !cfc::wmi::available(),
          "P1-2: retry inside the backoff window returns the cached error, no duplicate init");
    // 3) Reload/close resets the cached failure; recovered environment succeeds.
    cfc::wmi::close();
    native.open_rc = 0;
    err.clear();
    check(cfc::wmi::open(&err) && err.empty() && native.open_calls == 2 &&
              native.live_block != nullptr && cfc::wmi::available(),
          "P1-2: after close() the previously failing WMI init retries and succeeds");
    cfc::wmi::FanInfo info;
    check(cfc::wmi::read_fan_info(1, &info) && info.duty == 40 && native.exec_calls >= 1,
          "P1-2: the recovered session executes WMI methods through the fresh block");
    cfc::wmi::close();
    check(native.close_calls == 1 && native.free_calls == 2 && native.live_block == nullptr &&
              native.live_lib == nullptr && !cfc::wmi::available(),
          "P1-2: close() closes the block and unloads the library before the next probe");

    // 4) Fatal failure (missing export): no WmiOpenBlock call and the loaded
    //    library is released; close() still allows a later re-probe.
    native.reset();
    native.miss_exec_symbol = true;
    err.clear();
    check(!cfc::wmi::open(&err) && err.find("缺少 WMI 入口") != std::string::npos &&
              native.open_calls == 0 && native.free_calls == 1 && native.live_lib == nullptr,
          "P1-2: missing advapi32 export fails fatally and releases the library");
    err.clear();
    check(!cfc::wmi::open(&err) && native.load_calls == 1,
          "P1-2: fatal init failure is not retried automatically");
    cfc::wmi::close();
    native.miss_exec_symbol = false;
    err.clear();
    check(cfc::wmi::open(&err) && native.open_calls == 1 && native.live_block != nullptr,
          "P1-2: close() also resets a fatal init failure for a fresh probe");

    // 5) close() while a native WMI call is in flight waits for it instead of
    //    freeing the block/library under the running call.
    cfc::wmi::close(); // release the block left open by case 4 before resetting counters
    native.reset();
    native.exec_delay_ms = 50;
    err.clear();
    check(cfc::wmi::open(&err), "P1-2: reopen before overlap check");
    cfc::wmi::FanInfo overlap_info;
    std::thread reader([&] { cfc::wmi::read_fan_info(1, &overlap_info); });
    std::this_thread::sleep_for(5ms);
    cfc::wmi::close();
    reader.join();
    check(native.exec_calls >= 1 && !native.overlap_seen && !native.close_during_exec &&
              native.close_calls == 1,
          "P1-2: close() waits for an in-flight native WMI call; no unload or handle free overlaps it");

    // 6) Concurrent open/close/read callers are serialized into the single
    //    supervisor worker: no overlapping native calls, no lost handle.
    native.reset();
    native.exec_delay_ms = 0;
    cfc::wmi::close();
    std::atomic<bool> stop{false};
    std::atomic<int> bad_opens{0};
    std::thread t1([&] {
        for (int i = 0; i < 120; ++i) {
            std::string e;
            if (!cfc::wmi::open(&e) || !e.empty())
                ++bad_opens;
            cfc::wmi::FanInfo fi;
            cfc::wmi::read_fan_info(1, &fi);
        }
    });
    std::thread t2([&] {
        for (int i = 0; i < 120; ++i)
            cfc::wmi::close();
    });
    t1.join();
    t2.join();
    check(bad_opens.load() == 0 && !native.overlap_seen && !native.close_during_exec,
          "P1-2: concurrent open/close/read callers never overlap native calls or use freed handles");
    cfc::wmi::close();

    // 7) auto backend: after the first WMI failure fell back to PawnIO, the
    //    next make_real_ec("auto") (Reload) re-probes WMI and can select it.
    native.reset();
    native.open_rc = 5;
    {
        auto fallback = cfc::make_real_ec("auto"); // not initialised: leaves PawnIO untouched
        check(fallback && std::string(fallback->backend()) != "WMI",
              "P1-2 auto: a failing WMI probe falls back to the PawnIO backend");
    }
    native.open_rc = 0;
    {
        auto second = cfc::make_real_ec("auto");
        std::string init_err;
        const bool ok = second && second->init(&init_err);
        check(ok && std::string(second->backend()) == "WMI",
              "P1-2 auto: the next Reload re-probes WMI after a fallback and selects it when recovered");
        if (second)
            second.reset();
    }
    uninstall_fake_wmi_native();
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
// ---- P1-3: MSR critical / auxiliary channel isolation ----------------------

struct FakeMsrState {
    std::mutex mu;
    std::condition_variable cv;
    int next_handle = 0;
    int critical_handle = 0;
    int aux_handle = 0;
    std::atomic<int> open_calls{0};
    std::atomic<int> close_calls{0};
    std::atomic<int> read_calls{0};
    std::atomic<int> critical_reads{0};
    std::atomic<int> aux_reads{0};
    std::atomic<int> active_critical{0};
    std::atomic<int> max_active_critical{0};
    std::atomic<bool> fail_aux_open{false};
    std::atomic<bool> block_all_aux_reads{false};
    std::atomic<int> blocked_handle{0};
    std::atomic<bool> release_blocked{false};
    std::atomic<bool> fail_core_reads{false};
    std::atomic<int> pkg_margin{40};  // 100 - 40 = 60 C
    std::atomic<int> core_margin{45}; // 100 - 45 = 55 C
    std::atomic<int> core_read_delay_us{0};
};

void install_fake_msr(const std::shared_ptr<FakeMsrState>& st) {
    cfc::msr::set_test_hooks(cfc::msr::TestHooks{
        [st](void** out) -> long {
            std::lock_guard lk(st->mu);
            st->open_calls.fetch_add(1);
            if (st->fail_aux_open.load() && st->critical_handle != 0)
                return -1;
            const int id = ++st->next_handle;
            if (st->critical_handle == 0)
                st->critical_handle = id;
            else if (st->aux_handle == 0)
                st->aux_handle = id;
            *out = reinterpret_cast<void*>(static_cast<std::intptr_t>(id));
            return 0;
        },
        [st](void* h, std::uint32_t index, std::uint64_t* value) -> long {
            const int id = static_cast<int>(reinterpret_cast<std::intptr_t>(h));
            const bool critical = id == st->critical_handle;
            st->read_calls.fetch_add(1);
            if (critical) {
                st->critical_reads.fetch_add(1);
                const int now = st->active_critical.fetch_add(1) + 1;
                int prev = st->max_active_critical.load();
                while (now > prev && !st->max_active_critical.compare_exchange_weak(prev, now)) {
                }
            } else {
                st->aux_reads.fetch_add(1);
            }
            if (!critical && (st->block_all_aux_reads.load() ||
                              id == st->blocked_handle.load())) {
                std::unique_lock lk(st->mu);
                st->cv.wait(lk, [&] { return st->release_blocked.load(); });
            }
            const int delay = st->core_read_delay_us.load();
            if (index == 0x19C && delay > 0) {
                const auto until =
                    std::chrono::steady_clock::now() + std::chrono::microseconds(delay);
                while (std::chrono::steady_clock::now() < until) {
                }
            }
            if (critical)
                st->active_critical.fetch_sub(1);
            if (index == 0x19C && st->fail_core_reads.load())
                return -1;
            std::uint64_t v = 0;
            switch (index) {
            case 0x606:
                v = static_cast<std::uint64_t>(14) << 8; // 1 / 2^14 J per tick
                break;
            case 0x611:
                v = 0x100000;
                break;
            case 0x1A2:
                v = static_cast<std::uint64_t>(100) << 16; // TjMax 100 C
                break;
            case 0x1B1:
                v = (1ULL << 31) |
                    (static_cast<std::uint64_t>(st->pkg_margin.load()) << 16);
                break;
            case 0x19C:
                v = (1ULL << 31) |
                    (static_cast<std::uint64_t>(st->core_margin.load()) << 16);
                break;
            default:
                return -1;
            }
            *value = v;
            return 0;
        },
        [st](void*) -> long {
            st->close_calls.fetch_add(1);
            return 0;
        },
    });
}

void test_msr_channels_isolate_blocked_aux_and_serialize_critical() {
    auto st = std::make_shared<FakeMsrState>();
    install_fake_msr(st);
    {
        cfc::msr::Session session;
        std::string err;
        check(session.init(&err), "P1-3 msr session init opens the critical channel");
        check(st->open_calls.load() == 1 && st->critical_handle != 0 &&
                  st->aux_handle == 0,
              "P1-3 auxiliary MSR channel is opened lazily, not at init");
        std::uint64_t v = 0;
        check(session.read(0x1B1, &v) && ((v >> 16) & 0x7F) == 40,
              "P1-3 critical MSR channel reads the package temperature");

        // A non-critical call that never returns must only hold the auxiliary
        // channel's own lock; the critical temperature read stays responsive.
        st->block_all_aux_reads.store(true);
        std::thread aux_thread([&] {
            std::uint64_t aux_v = 0;
            session.read_aux(0x611, &aux_v);
        });
        const bool entered = wait_until([&] { return st->aux_reads.load() >= 1; }, 800ms);
        check(entered && st->open_calls.load() == 2 && st->aux_handle != 0 &&
                  st->aux_handle != st->critical_handle,
              "P1-3 aux channel uses its own PawnIO handle distinct from critical");
        const auto started = Clock::now();
        std::uint64_t pkg = 0;
        const bool crit_ok = session.read(0x1B1, &pkg);
        const auto elapsed =
            std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - started);
        check(crit_ok && ((pkg >> 16) & 0x7F) == 40 && elapsed < 200ms,
              "P1-3 critical MSR read completes while auxiliary MSR call is blocked");
        st->release_blocked.store(true);
        st->cv.notify_all();
        aux_thread.join();
        st->release_blocked.store(false);
        st->block_all_aux_reads.store(false);
        std::uint64_t after = 0;
        check(session.read_aux(0x611, &after) && after == 0x100000,
              "P1-3 auxiliary channel resumes after the blocked call returns");

        // The channel lock is retained: concurrent critical reads serialize.
        st->core_read_delay_us.store(150);
        std::vector<std::thread> readers;
        for (int t = 0; t < 2; ++t) {
            readers.emplace_back([&] {
                for (int i = 0; i < 8; ++i) {
                    std::uint64_t core = 0;
                    session.read(0x19C, &core);
                }
            });
        }
        for (auto& th : readers)
            th.join();
        st->core_read_delay_us.store(0);
        check(st->max_active_critical.load() == 1,
              "P1-3 critical MSR channel keeps a per-channel lock (no concurrent native calls)");
    }
    check(st->close_calls.load() >= 2,
          "P1-3 session destruction closes both channel handles");

    // Aux open failure is cached per session and never disables the critical
    // channel; a new session (Reload) retries.
    const auto reset_fake_channels = [&] {
        std::lock_guard lk(st->mu);
        st->critical_handle = 0;
        st->aux_handle = 0;
    };
    reset_fake_channels();
    st->fail_aux_open.store(true);
    {
        cfc::msr::Session failed_aux;
        std::string err;
        const int opens_base = st->open_calls.load();
        check(failed_aux.init(&err) && st->open_calls.load() == opens_base + 1,
              "P1-3 critical init succeeds while aux open will fail");
        std::uint64_t v = 0;
        const bool first = failed_aux.read_aux(0x611, &v);
        const int opens_after_first = st->open_calls.load();
        const bool second = failed_aux.read_aux(0x611, &v);
        check(!first && !second && failed_aux.aux_unavailable() &&
                  opens_after_first == opens_base + 2 &&
                  st->open_calls.load() == opens_after_first,
              "P1-3 aux open failure is reported and cached without repeated open attempts");
        check(failed_aux.read(0x1B1, &v),
              "P1-3 critical channel still works after aux open failure");
    }
    reset_fake_channels();
    st->fail_aux_open.store(false);
    {
        cfc::msr::Session fresh;
        std::string err;
        std::uint64_t v = 0;
        check(fresh.init(&err) && fresh.read_aux(0x611, &v) && v == 0x100000,
              "P1-3 a fresh session (Reload) retries the auxiliary channel");
    }
    cfc::msr::set_test_hooks({});
}

void test_msr_timed_sensors_stuck_aux_and_reload_isolation() {
    auto st = std::make_shared<FakeMsrState>();
    install_fake_msr(st);
    cfc::sensors_test::set_test_topology({8});
    cfc::sensors_test::set_disable_gpu_detection_for_test(true);

    auto old_timed = cfc::make_timed_sensors(cfc::make_real_sensors("auto", "pawnio"),
                                             std::chrono::milliseconds(150), false);
    std::string err;
    check(old_timed->open(&err) && old_timed->temp_source_name() == "MSR",
          "P1-3 real sensors open through fake PawnIO channels");
    check(st->critical_handle != 0 && st->aux_handle != 0 && st->aux_reads.load() > 0,
          "P1-3 debug metadata at open runs on the auxiliary MSR channel");
    const int old_aux = st->aux_handle;

    const auto first = old_timed->cpu_temp_c();
    check(first && *first == 60, "P1-3 auto CPU temperature reads max(package, core)");

    // Hang the old auxiliary channel (energy display) permanently.
    st->blocked_handle.store(old_aux);
    const auto energy_started = Clock::now();
    const auto energy = old_timed->cpu_energy_uj();
    const auto energy_elapsed =
        std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - energy_started);
    check(!energy && energy_elapsed >= std::chrono::milliseconds(100) &&
              energy_elapsed < std::chrono::milliseconds(1000),
          "P1-3 a stuck aux MSR call times out as display-only energy");
    check(st->aux_reads.load() > 0 && !old_timed->unresponsive(),
          "P1-3 aux timeout does not mark the core temperature channel unresponsive");

    const auto core_started = Clock::now();
    const auto second = old_timed->cpu_temp_c();
    const auto core_elapsed =
        std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - core_started);
    const auto core_elapsed_us =
        std::chrono::duration_cast<std::chrono::microseconds>(Clock::now() - core_started).count();
    std::printf("[perf] msr_critical_temp_while_aux_blocked_us=%lld aux_timeout_ms=%lld\n",
                static_cast<long long>(core_elapsed_us),
                static_cast<long long>(energy_elapsed.count()));
    check(second && *second == 60 && core_elapsed < std::chrono::milliseconds(200),
          "P1-3 core temperature still reads promptly while old aux call is stuck");

    // Reload: a fresh sensors object gets fresh MSR handles while the old
    // stuck worker still holds the old auxiliary handle.
    auto fresh_timed = cfc::make_timed_sensors(cfc::make_real_sensors("auto", "pawnio"),
                                               std::chrono::milliseconds(150), false);
    std::string fresh_err;
    check(fresh_timed->open(&fresh_err) && st->critical_handle != 0 &&
              fresh_timed->cpu_temp_c().value_or(-1) == 60,
          "P1-3 fresh session after Reload reads core temperature while old aux call is stuck");
    const auto fresh_energy = fresh_timed->cpu_energy_uj();
    check(fresh_energy.has_value(),
          "P1-3 fresh session auxiliary channel works independently of the stuck old one");

    st->release_blocked.store(true);
    st->cv.notify_all();
    fresh_timed.reset();
    old_timed.reset();
    const bool handles_closed =
        wait_until([&] { return st->close_calls.load() >= 4; }, 2500ms);
    check(handles_closed,
          "P1-3 old and fresh Session handles are released after the stuck call returns");
    cfc::sensors_test::set_disable_gpu_detection_for_test(false);
    cfc::sensors_test::clear_test_topology();
    cfc::msr::set_test_hooks({});
}

// ---- P2-3: CPU auto hottest-core scan cache --------------------------------

void test_cpu_auto_core_scan_cache_and_hot_refresh() {
    auto st = std::make_shared<FakeMsrState>();
    install_fake_msr(st);
    cfc::sensors_test::set_test_topology({8});
    cfc::sensors_test::set_core_scan_ttl(std::chrono::milliseconds(200));
    cfc::sensors_test::set_disable_gpu_detection_for_test(true);
    {
        auto sensors = cfc::make_real_sensors("auto", "pawnio");
        std::string err;
        check(sensors->open(&err), "P2-3 auto sensors open with fake MSR");
        st->critical_reads.store(0);

        // 1) First sample: package + full 8-core scan.
        const auto t1 = sensors->cpu_temp_c();
        check(t1 && *t1 == 60 && st->critical_reads.load() == 9,
              "P2-3 first auto sample scans package plus every logical CPU");

        // 2) Within TTL and cool: package only, cached core reused.
        st->core_margin.store(30); // 70 C, would win if rescanned
        const auto t2 = sensors->cpu_temp_c();
        check(t2 && *t2 == 60 && st->critical_reads.load() == 10,
              "P2-3 cool sample within TTL reads only the package MSR (core scan cached)");

        // 3) TTL expiry: full rescan observes the raised core temperature.
        std::this_thread::sleep_for(std::chrono::milliseconds(240));
        const auto t3 = sensors->cpu_temp_c();
        check(t3 && *t3 == 70 && st->critical_reads.load() == 19,
              "P2-3 expired TTL forces a fresh full core scan");
        const auto t4 = sensors->cpu_temp_c();
        check(t4 && *t4 == 70 && st->critical_reads.load() == 20,
              "P2-3 fresh cool core result is cached again");

        // 4) Cached hot core (>= 80 C) forces a full scan on every sample.
        st->core_margin.store(20); // 80 C
        std::this_thread::sleep_for(std::chrono::milliseconds(240));
        const auto t5 = sensors->cpu_temp_c();
        check(t5 && *t5 == 80 && st->critical_reads.load() == 29,
              "P2-3 hot core value is observed on the first rescan");
        const auto t6 = sensors->cpu_temp_c();
        check(t6 && *t6 == 80 && st->critical_reads.load() == 38,
              "P2-3 a cached hot core is never reused: every sample rescans");

        // 5) Hot package also forces a full scan even with a cool cached core.
        st->core_margin.store(45);  // 55 C
        st->pkg_margin.store(15);   // 85 C
        std::this_thread::sleep_for(std::chrono::milliseconds(240));
        const auto t7 = sensors->cpu_temp_c();
        check(t7 && *t7 == 85 && st->critical_reads.load() == 47,
              "P2-3 hot package sample performs a fresh core scan");
        const auto t8 = sensors->cpu_temp_c();
        check(t8 && *t8 == 85 && st->critical_reads.load() == 56,
              "P2-3 hot package keeps refreshing every sample without waiting for TTL");

        // 6) Cool down; expired scan fails -> package only, never a stale core.
        st->pkg_margin.store(40);  // 60 C
        st->core_margin.store(35); // 65 C
        const auto t9 = sensors->cpu_temp_c();
        const int reads_after_t9 = st->critical_reads.load();
        check(t9 && *t9 == 60 && reads_after_t9 == 57,
              "P2-3 cooled sample within TTL uses cached cool core again");
        st->fail_core_reads.store(true);
        st->pkg_margin.store(38); // 62 C
        std::this_thread::sleep_for(std::chrono::milliseconds(240));
        const auto t10 = sensors->cpu_temp_c();
        check(t10 && *t10 == 62 && st->critical_reads.load() == 66,
              "P2-3 failed core refresh after TTL falls back to package only (no stale core)");
        st->fail_core_reads.store(false);
        st->core_margin.store(25); // 75 C
        const auto t11 = sensors->cpu_temp_c();
        check(t11 && *t11 == 75 && st->critical_reads.load() == 75,
              "P2-3 core scan recovers after a failed refresh");
    }
    cfc::sensors_test::set_core_scan_ttl(std::chrono::milliseconds(0));
    cfc::sensors_test::set_disable_gpu_detection_for_test(false);
    cfc::sensors_test::clear_test_topology();
    cfc::msr::set_test_hooks({});
}

void test_cpu_auto_core_scan_dynamic_ttl_policy() {
    auto st = std::make_shared<FakeMsrState>();
    install_fake_msr(st);
    cfc::sensors_test::set_test_topology({8});
    cfc::sensors_test::set_core_scan_ttl(std::chrono::milliseconds(0)); // default 2000 ms
    cfc::sensors_test::set_disable_gpu_detection_for_test(true);
    {
        auto sensors = cfc::make_real_sensors("auto", "pawnio");
        std::string err;
        check(sensors->open(&err), "TTL policy: auto sensors open with fake MSR");
        st->critical_reads.store(0);

        // A) Single core jumps to 80 C while package stays at 60 C. With the
        // old 5 s TTL the core was hidden for up to 5 s; the new 2 s base TTL
        // bounds detection to ~2 s.
        const auto scan_t0 = Clock::now();
        const auto a0 = sensors->cpu_temp_c();
        check(a0 && *a0 == 60 && st->critical_reads.load() == 9,
              "TTL policy: initial cool sample scans package + all 8 cores");
        st->core_margin.store(20); // hottest core 80 C, package unchanged at 60 C
        std::this_thread::sleep_for(std::chrono::milliseconds(250));
        const auto a1 = sensors->cpu_temp_c();
        check(a1 && *a1 == 60 && st->critical_reads.load() == 10,
              "TTL policy: within the 2 s cool TTL only package is read (no needless MSR scan)");
        std::this_thread::sleep_for(std::chrono::milliseconds(1900)); // total > 2.1 s
        const auto a2 = sensors->cpu_temp_c();
        const auto detect_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                                   Clock::now() - scan_t0)
                                   .count();
        std::printf("[perf] core_hot_detect_ms=%lld default_ttl_ms=2000 reads=%d\n",
                    static_cast<long long>(detect_ms), st->critical_reads.load());
        check(a2 && *a2 == 80 && detect_ms >= 2000 && detect_ms < 3200,
              "TTL policy: single hot core (package unchanged) is detected at the 2 s TTL boundary, not 5 s");

        // B) With a long configured TTL, a +2 C package rise triggers an
        // immediate full rescan and finds a core jump too.
        cfc::sensors_test::set_core_scan_ttl(std::chrono::milliseconds(5000));
        st->core_margin.store(45); // 55 C
        st->pkg_margin.store(40);  // 60 C
        const int before_b0 = st->critical_reads.load();
        const auto b0 = sensors->cpu_temp_c(); // cached core was hot -> rescans and cools cache
        const int reads_b0 = st->critical_reads.load();
        check(b0 && *b0 == 60 && reads_b0 == before_b0 + 9,
              "TTL policy: cooling rescan stores a cool core reading");
        st->core_margin.store(20); // core jumps to 80 C again
        st->pkg_margin.store(38);  // package +2 C (60 -> 62 C), far below hot threshold
        const auto b1 = sensors->cpu_temp_c();
        check(b1 && *b1 == 80 && st->critical_reads.load() == reads_b0 + 9,
              "TTL policy: a small package rise triggers a full core scan before the long TTL");

        // B2) Warm (>= 75 C) shortens the scan TTL to 1 s even when the base
        // TTL is 5 s: cached 76 C rescans after ~1.1 s, not after 5 s.
        st->core_margin.store(24); // 76 C
        st->pkg_margin.store(40);  // 60 C
        const auto w0 = sensors->cpu_temp_c(); // cached core 80 -> hot -> rescans to 76
        const int reads_w0 = st->critical_reads.load();
        check(w0 && *w0 == 76,
              "TTL policy: warm core (76 C) is observed by a full rescan");
        std::this_thread::sleep_for(std::chrono::milliseconds(1100));
        const auto w1 = sensors->cpu_temp_c();
        check(w1 && *w1 == 76 && st->critical_reads.load() == reads_w0 + 9,
              "TTL policy: warm temperature rescans at ~1 s (warm TTL shorter than 5 s base TTL)");

        // C) Stable cool state with a long TTL keeps the MSR scan cached: each
        // sample reads only the package MSR.
        st->core_margin.store(45); // 55 C
        st->pkg_margin.store(40);  // 60 C
        cfc::sensors_test::set_core_scan_ttl(std::chrono::milliseconds(200));
        std::this_thread::sleep_for(std::chrono::milliseconds(220));
        const auto c0 = sensors->cpu_temp_c(); // cached core was warm -> rescans and cools cache
        cfc::sensors_test::set_core_scan_ttl(std::chrono::milliseconds(5000));
        check(c0 && *c0 == 60, "TTL policy: cool stable baseline restored");
        st->critical_reads.store(0);
        bool stable_ok = true;
        for (int i = 0; i < 5; ++i) {
            const auto t = sensors->cpu_temp_c();
            if (!t || *t != 60)
                stable_ok = false;
        }
        const int stable_reads = st->critical_reads.load();
        std::printf("[perf] cool_cached_5_samples_msr_reads=%d (no_cache_would_be=%d)\n",
                    stable_reads, 5 * 9);
        check(stable_ok && stable_reads == 5,
              "TTL policy: 5 stable cool samples issue only 5 package MSR reads, not 5 full scans");

        // D) Topology change (8 -> 4 logical CPUs) invalidates the cache: the
        // next sample immediately rescans package + 4 cores and uses the new
        // topology count.
        cfc::sensors_test::set_test_topology({4});
        const int before_topo = st->critical_reads.load();
        const auto d0 = sensors->cpu_temp_c();
        const int topo_reads = st->critical_reads.load() - before_topo;
        check(d0 && *d0 == 60 && topo_reads == 5,
              "TTL policy: topology change invalidates the cached core scan immediately");
        const int before_after_topo = st->critical_reads.load();
        const auto d1 = sensors->cpu_temp_c();
        check(d1 && *d1 == 60 && st->critical_reads.load() == before_after_topo + 1,
              "TTL policy: after invalidation the new topology cached sample reads package only");

        // E) Failure must never leave an old core value visible: force the
        // core scan to fail on an expired refresh; result is package-only.
        cfc::sensors_test::set_core_scan_ttl(std::chrono::milliseconds(150));
        std::this_thread::sleep_for(std::chrono::milliseconds(180));
        st->fail_core_reads.store(true);
        st->pkg_margin.store(38); // 62 C package
        st->core_margin.store(15); // would be 85 C if stale/read succeeded
        const int before_fail = st->critical_reads.load();
        const auto e0 = sensors->cpu_temp_c();
        const int fail_reads = st->critical_reads.load() - before_fail;
        check(e0 && *e0 == 62 && fail_reads == 5,
              "TTL policy: failed core refresh reports package only (62 C), never the old cached core");
        const int before_fail2 = st->critical_reads.load();
        const auto e1 = sensors->cpu_temp_c();
        check(e1 && *e1 == 62 && st->critical_reads.load() > before_fail2,
              "TTL policy: invalidated cache retries the scan instead of reusing old core data");
        st->fail_core_reads.store(false);
        st->core_margin.store(25); // 75 C
        const auto e2 = sensors->cpu_temp_c();
        check(e2 && *e2 == 75,
              "TTL policy: core scan recovers on the next successful read");
    }
    cfc::sensors_test::set_core_scan_ttl(std::chrono::milliseconds(0));
    cfc::sensors_test::set_disable_gpu_detection_for_test(false);
    cfc::sensors_test::clear_test_topology();
    cfc::msr::set_test_hooks({});
}

void test_cpu_auto_core_scan_scale_by_logical_processors() {
    cfc::sensors_test::set_disable_gpu_detection_for_test(true);
    const std::vector<std::vector<std::uint32_t>> topologies = {
        {4}, {8}, {16}, {24}, {32}, {32, 16}};
    bool all_counts_ok = true;
    for (const auto& topo : topologies) {
        auto st = std::make_shared<FakeMsrState>();
        install_fake_msr(st);
        cfc::sensors_test::set_test_topology(topo);
        cfc::sensors_test::set_core_scan_ttl(std::chrono::milliseconds(5000));
        st->core_read_delay_us.store(200); // simulated per-MSR native cost
        auto sensors = cfc::make_real_sensors("auto", "pawnio");
        std::string err;
        if (!sensors->open(&err)) {
            all_counts_ok = false;
            continue;
        }
        std::uint32_t logical = 0;
        for (auto n : topo)
            logical += n;
        st->critical_reads.store(0);
        const auto full_start = Clock::now();
        const auto full_t = sensors->cpu_temp_c();
        const auto full_us = std::chrono::duration_cast<std::chrono::microseconds>(
                                 Clock::now() - full_start)
                                 .count();
        const int full_reads = st->critical_reads.load();
        const auto cached_start = Clock::now();
        const auto cached_t = sensors->cpu_temp_c();
        const auto cached_us = std::chrono::duration_cast<std::chrono::microseconds>(
                                   Clock::now() - cached_start)
                                   .count();
        const int cached_reads = st->critical_reads.load() - full_reads;
        std::printf("[perf] logical=%u full_scan=%lldus cached=%lldus msr_reads_full=%d "
                    "msr_reads_cached=%d\n",
                    logical, static_cast<long long>(full_us), static_cast<long long>(cached_us),
                    full_reads, cached_reads);
        if (!full_t || !cached_t || full_reads != static_cast<int>(logical) + 1 ||
            cached_reads != 1 || cached_us >= full_us) {
            all_counts_ok = false;
        }
        sensors.reset();
        cfc::msr::set_test_hooks({});
        cfc::sensors_test::clear_test_topology();
    }
    check(all_counts_ok,
          "P2-3 full scan reads 1 MSR per logical CPU + package; cached sample reads 1 MSR");
    cfc::sensors_test::set_disable_gpu_detection_for_test(false);
}

// ---- P2-1: first start takes an immediate sample ---------------------------

void test_first_start_samples_immediately_and_start_is_idempotent() {
    const auto cfg = make_config(200);
    auto curves = cfc::default_curves();
    curves.interval_sec = 10; // a full interval wait would be 10 s
    curves.show_rpm = false;
    curves.show_power = false;
    FakeEc ec;
    FakeSensors sensors;
    sensors.cpu_temp = 40;
    cfc::Control control(cfg, ec, sensors, &curves);
    std::string err;
    check(control.probe(&err), "P2-1 probe succeeds before first start");
    sensors.cpu_temp = 65;
    const int before_start = sensors.cpu_reads.load();

    const auto started = Clock::now();
    control.start(true);
    const auto start_elapsed =
        std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - started);
    const bool sampled = wait_until(
        [&] { return control.snapshot().fans[0].temp == 65; }, 900ms);
    const auto sample_elapsed =
        std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - started);
    std::printf("[perf] p21_first_sample_ms=%lld interval_sec=10 start_call_ms=%lld\n",
                static_cast<long long>(sample_elapsed.count()),
                static_cast<long long>(start_elapsed.count()));
    check(started.time_since_epoch().count() != 0 && start_elapsed < std::chrono::milliseconds(100) &&
              sampled && sample_elapsed < std::chrono::milliseconds(900),
          "P2-1 first start publishes a valid sample immediately, without the 10 s interval");
    check(sensors.cpu_reads.load() == before_start + 1,
          "P2-1 first start performs exactly one immediate sampler read");

    // Repeated start() calls must not create duplicate worker sets.
    control.start(true);
    control.start(true);
    std::this_thread::sleep_for(150ms);
    check(sensors.cpu_reads.load() == before_start + 1,
          "P2-1 repeated start() is idempotent and creates no duplicate sampler task");

    control.stop();
    const int before_restart = sensors.cpu_reads.load();
    control.start(true);
    const bool restarted = wait_until(
        [&] { return sensors.cpu_reads.load() >= before_restart + 1; }, 900ms);
    std::this_thread::sleep_for(60ms);
    check(restarted && control.snapshot().fans[0].temp == 65 &&
              sensors.cpu_reads.load() == before_restart + 1,
          "P2-1 start() after stop() (hot update path) works and creates one sampler");
    control.stop();
}

void test_first_start_failure_enters_safe_fault_policy() {
    const auto cfg = make_config(200);
    auto curves = cfc::default_curves();
    curves.interval_sec = 1;
    curves.show_rpm = false;
    curves.show_power = false;
    FakeEc ec;
    FakeSensors sensors;
    sensors.cpu_temp = 60;
    cfc::Control control(cfg, ec, sensors, &curves);
    std::string err;
    check(control.probe(&err), "P2-1 probe succeeds before failing immediate sample");
    sensors.cpu_temp_fail = true;
    const int before = sensors.cpu_reads.load();
    control.start(true);
    const bool first_failed = wait_until(
        [&] { return sensors.cpu_reads.load() >= before + 1; }, 800ms);
    std::this_thread::sleep_for(80ms);
    const auto after_one = control.snapshot();
    check(first_failed && !after_one.cpu_temp_fault && after_one.fans[0].temp == 60,
          "P2-1 failed immediate sample keeps the fresh probe() temperature during the grace window");
    const bool faulted = wait_until(
        [&] { return control.snapshot().cpu_temp_fault; }, 3500ms);
    const bool auto_returned = wait_until(
        [&] { return ec.is_auto(1) && ec.is_auto(2); }, 1200ms);
    check(faulted && auto_returned && !control.snapshot().auto_restore_failed,
          "P2-1 sustained immediate-sample failure reaches the sensor fault policy and hands fans to EC auto");
    control.stop();
}

class SlowFirstSampleSensors final : public cfc::ISensors {
public:
    bool open(std::string*) override { return true; }
    std::optional<int> cpu_temp_c() override {
        const int n = calls.fetch_add(1) + 1;
        if (n == 1)
            return 50; // probe()
        std::this_thread::sleep_for(std::chrono::milliseconds(300));
        return 60;
    }
    std::optional<std::uint64_t> cpu_energy_uj() override { return std::nullopt; }
    cfc::GpuPresence gpu_presence() const override { return cfc::GpuPresence::Absent; }
    cfc::QueryStatus gpu_meter(cfc::GpuMeter*) override { return cfc::QueryStatus::Failed; }
    cfc::QueryStatus gpu_clients(const std::vector<std::string>&,
                                 cfc::GpuProcList*) override {
        return cfc::QueryStatus::Failed;
    }
    std::atomic<int> calls{0};
};

void test_first_start_hardware_read_runs_off_caller_thread() {
    const auto cfg = make_config(200);
    auto curves = cfc::default_curves();
    curves.interval_sec = 10;
    curves.show_rpm = false;
    curves.show_power = false;
    FakeEc ec;
    SlowFirstSampleSensors sensors;
    cfc::Control control(cfg, ec, sensors, &curves);
    std::string err;
    check(control.probe(&err), "P2-1 slow-sensor probe succeeds");
    const auto started = Clock::now();
    control.start(true);
    const auto start_elapsed =
        std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - started);
    const bool sampled = wait_until(
        [&] { return control.snapshot().fans[0].temp == 60; }, 1500ms);
    check(start_elapsed < std::chrono::milliseconds(100) && sampled,
          "P2-1 start() returns immediately; the slow first sample runs on the sampler worker");
    control.stop();
}

void test_engine_first_start_and_reload_sample_immediately() {
    const auto base = std::filesystem::temp_directory_path() / "cfc_control_tests" / "engine-p21";
    std::error_code fs_ec;
    std::filesystem::remove_all(base, fs_ec);
    std::filesystem::create_directories(base, fs_ec);
    const std::string config_path = (base / "config.toml").string();
    auto curves = cfc::default_curves();
    curves.interval_sec = 10;
    curves.show_rpm = false;
    curves.show_power = false;
    check(cfc::save_curves((base / "curve.toml").string(), curves),
          "P2-1 engine fixture writes curve.toml");

    auto fake_ec = std::make_shared<EngineFakeEc>();
    auto fake_sensors = std::make_shared<EngineFakeSensors>();
    fake_sensors->temp.store(55);
    cfc::set_backend_factories(
        [fake_ec](const std::string&) -> std::shared_ptr<cfc::IEc> { return fake_ec; },
        [fake_sensors](const std::string&, const std::string&)
            -> std::shared_ptr<cfc::ISensors> { return fake_sensors; });
    cfc::Engine engine;
    std::string err;
    const auto first_started = Clock::now();
    const bool started = engine.start(config_path, &err);
    const auto first_start_ms =
        std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - first_started).count();
    const bool sampled = started && wait_until(
        [&] { return engine.snapshot().fans[0].temp == 55; }, 1200ms);
    const int reads_after_first = fake_sensors->cpu_reads.load();
    check(sampled && reads_after_first == 2,
          "P2-1 engine first start samples immediately (probe + one sample) without waiting 10 s");

    const auto reload_started = Clock::now();
    const bool reloaded = engine.start(config_path, &err);
    const auto reload_ms =
        std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - reload_started).count();
    const bool resampled = reloaded && wait_until(
        [&] { return fake_sensors->cpu_reads.load() >= reads_after_first + 1; }, 1200ms);
    std::this_thread::sleep_for(60ms);
    const int reads_after_reload = fake_sensors->cpu_reads.load();
    const int reload_temp = engine.snapshot().fans[0].temp;
    const auto stop_started = Clock::now();
    engine.stop();
    const auto stop_ms =
        std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - stop_started).count();
    std::printf("[perf] engine_fake start_ms=%lld reload_ms=%lld stop_ms=%lld "
                "reads_first=%d reads_after_reload=%d\n",
                static_cast<long long>(first_start_ms), static_cast<long long>(reload_ms),
                static_cast<long long>(stop_ms), reads_after_first, reads_after_reload);
    check(resampled && reload_temp == 55 &&
              reads_after_reload == reads_after_first + 2,
          "P2-1 reload also samples once immediately and creates no duplicate sampler");
    engine.stop();
    cfc::set_backend_factories({}, {});
    std::filesystem::remove_all(base, fs_ec);
}

void test_ui_retry_waiting_pause_and_supersede_rules() {
    using namespace cfc::ui_retry;
    State waiting;
    waiting.auto_retry_waiting = true;
    const PauseButton pb_wait = pause_button(waiting);
    check(pb_wait.enabled && std::wcscmp(pb_wait.label, L"暂停调速") == 0,
          "P2-4 pause button is enabled during auto-retry wait and shows the action it performs");
    check(decide_pause(waiting) == PauseAction::CancelRetryAndPause,
          "P2-4 pause during auto-retry wait cancels the pending retry instead of being ignored");
    check(decide_retry_timer(waiting) == RetryTimerDecision::StartAttempt,
          "P2-4 armed retry timer starts an attempt when idle");

    State paused = waiting;
    paused.auto_retry_waiting = false;
    paused.paused = true;
    const PauseButton pb_paused = pause_button(paused);
    check(pb_paused.enabled && std::wcscmp(pb_paused.label, L"开始调速") == 0 &&
              decide_pause(paused) == PauseAction::Start,
          "P2-4 after cancelling, the button offers resume and starts the engine");
    check(decide_retry_timer(paused) == RetryTimerDecision::Ignore,
          "P2-4 a stale timer callback after pause cancellation never starts the engine");

    State stale_waiting_but_paused = waiting;
    stale_waiting_but_paused.paused = true;
    check(decide_retry_timer(stale_waiting_but_paused) == RetryTimerDecision::Ignore &&
              decide_pause(stale_waiting_but_paused) == PauseAction::Start,
          "P2-4 paused state blocks a retry even if the waiting flag were still set; resume supersedes it");

    State busy = waiting;
    busy.engine_busy = true;
    busy.starting = true;
    check(decide_retry_timer(busy) == RetryTimerDecision::Reschedule,
          "P2-4 retry timer reschedules while another engine operation is in flight");
    check(decide_pause(busy) == PauseAction::None && !pause_button(busy).enabled,
          "P2-4 pause is disabled and a no-op while a start/stop is in flight");

    State reload = waiting;
    reload.reload_after_op = true;
    check(decide_retry_timer(reload) == RetryTimerDecision::Ignore &&
              start_failure_is_superseded(reload),
          "P2-4 a reload supersedes the pending retry and its failure handling");

    State exiting = waiting;
    exiting.shutting_down = true;
    check(decide_retry_timer(exiting) == RetryTimerDecision::Ignore &&
              decide_pause(exiting) == PauseAction::None && !pause_button(exiting).enabled &&
              start_failure_is_superseded(exiting),
          "P2-4 exit cancels the pending retry, disables pause and ignores late failures");

    State terminal;
    terminal.error = true;
    check(!pause_button(terminal).enabled && decide_pause(terminal) == PauseAction::None,
          "P2-4 a terminal error keeps pause disabled");

    // waiting -> pause cancels -> resume starts once -> in-flight button is disabled.
    State seq = waiting;
    const PauseAction act = decide_pause(seq);
    if (act == PauseAction::CancelRetryAndPause) {
        seq.auto_retry_waiting = false;
        seq.paused = true;
    }
    const bool cancelled = act == PauseAction::CancelRetryAndPause &&
                           decide_retry_timer(seq) == RetryTimerDecision::Ignore &&
                           decide_pause(seq) == PauseAction::Start;
    seq.paused = false;
    seq.engine_busy = true;
    seq.starting = true;
    check(cancelled && decide_pause(seq) == PauseAction::None,
          "P2-4 waiting->pause->resume sequence cancels the timer and allows only one start");
}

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

// ---- P1-1: auxiliary sensor/EC reads must never block CPU control ----------

struct BlockingAuxState {
    mutable std::mutex mu;
    std::condition_variable cv;
    // 1 = energy, 2 = GPU meter, 3 = GPU clients
    std::atomic<int> channel{0};
    std::atomic<int> block_on_call{0};
    std::atomic<bool> entered{false};
    std::atomic<bool> release{false};
    std::atomic<bool> alive{true};
    std::atomic<bool> saw_alive_after_release{false};
    std::atomic<int> cpu_reads{0};
    std::atomic<int> cpu_temp{50};
    std::atomic<int> presence{0}; // GpuPresence: 0 Absent, 1 Present
    std::atomic<int> gpu_util{0};
    std::atomic<int> gpu_initial{60};
    std::atomic<int> gpu_recovered{67};
    std::atomic<int> stale_gpu_temp{99};
    std::atomic<std::uint64_t> energy{0};
    std::atomic<int> energy_calls{0};
    std::atomic<int> gpu_meter_calls{0};
    std::atomic<int> gpu_clients_calls{0};

    bool should_block(int ch, int call) {
        if (channel.load(std::memory_order_acquire) != ch)
            return false;
        int expected = call;
        return block_on_call.compare_exchange_strong(expected, 0, std::memory_order_acq_rel);
    }

    void block_now() {
        entered.store(true, std::memory_order_release);
        std::unique_lock lock(mu);
        cv.notify_all();
        cv.wait_for(lock, std::chrono::milliseconds(8000), [&] { return release.load(); });
        saw_alive_after_release.store(alive.load(std::memory_order_acquire),
                                       std::memory_order_release);
    }

    void unblock() {
        {
            std::lock_guard lock(mu);
            release.store(true, std::memory_order_release);
        }
        cv.notify_all();
    }
};

class BlockingAuxSensors final : public cfc::ISensors {
public:
    explicit BlockingAuxSensors(std::shared_ptr<BlockingAuxState> state)
        : state_(std::move(state)) {}
    ~BlockingAuxSensors() override { state_->alive.store(false, std::memory_order_release); }

    bool open(std::string*) override { return true; }
    std::optional<int> cpu_temp_c() override {
        state_->cpu_reads.fetch_add(1);
        return state_->cpu_temp.load(std::memory_order_acquire);
    }
    std::optional<std::uint64_t> cpu_energy_uj() override {
        const int call = state_->energy_calls.fetch_add(1) + 1;
        if (state_->should_block(1, call)) {
            const std::uint64_t stale = state_->energy.load(std::memory_order_acquire);
            state_->energy.fetch_add(5'000'000ULL, std::memory_order_acq_rel);
            state_->block_now();
            return stale; // old value captured before the block
        }
        return state_->energy.fetch_add(5'000'000ULL, std::memory_order_acq_rel) + 5'000'000ULL;
    }
    void detect_gpu() override {}
    cfc::GpuPresence gpu_presence() const override {
        return state_->presence.load(std::memory_order_acquire) ? cfc::GpuPresence::Present
                                                                : cfc::GpuPresence::Absent;
    }
    cfc::QueryStatus gpu_meter(cfc::GpuMeter* out) override {
        if (!out)
            return cfc::QueryStatus::Failed;
        const int call = state_->gpu_meter_calls.fetch_add(1) + 1;
        if (state_->should_block(2, call)) {
            state_->block_now();
            *out = {state_->stale_gpu_temp.load(std::memory_order_acquire), 77.0, 0, true};
            return cfc::QueryStatus::Ok;
        }
        const int temp = call == 1 ? state_->gpu_initial.load(std::memory_order_acquire)
                                   : state_->gpu_recovered.load(std::memory_order_acquire);
        *out = {temp, 20.0, state_->gpu_util.load(std::memory_order_acquire), true};
        return cfc::QueryStatus::Ok;
    }
    cfc::QueryStatus gpu_clients(const std::vector<std::string>&,
                                 cfc::GpuProcList* out) override {
        if (!out)
            return cfc::QueryStatus::Failed;
        const int call = state_->gpu_clients_calls.fetch_add(1) + 1;
        if (state_->should_block(3, call)) {
            state_->block_now();
            // Obsolete idle result from before the block: must be discarded.
            out->names.clear();
            out->unidentified = false;
            out->in_use = false;
            return cfc::QueryStatus::Ok;
        }
        out->names = {"test-client.exe"};
        out->unidentified = false;
        out->in_use = true;
        return cfc::QueryStatus::Ok;
    }
    std::string temp_source_name() const override { return "blocking-aux"; }
    std::string cpu_temp_debug() const override { return "fast-debug"; }

private:
    std::shared_ptr<BlockingAuxState> state_;
};

struct RpmBlockState {
    RpmBlockState() {
        speed[0].store(20);
        speed[1].store(20);
    }
    std::mutex mu;
    std::condition_variable cv;
    std::atomic<int> block_on_call{1};
    std::atomic<bool> entered{false};
    std::atomic<bool> release{false};
    std::atomic<bool> alive{true};
    std::atomic<bool> saw_alive_after_release{false};
    std::atomic<int> rpm_calls{0};
    std::atomic<int> speed_calls{0};
    std::atomic<int> auto_calls{0};
    std::atomic<int> speed[2];

    bool should_block(int call) {
        int expected = call;
        return block_on_call.compare_exchange_strong(expected, 0, std::memory_order_acq_rel);
    }
    void block_now() {
        entered.store(true, std::memory_order_release);
        std::unique_lock lock(mu);
        cv.notify_all();
        cv.wait_for(lock, std::chrono::milliseconds(8000), [&] { return release.load(); });
        saw_alive_after_release.store(alive.load(std::memory_order_acquire),
                                       std::memory_order_release);
    }
    void unblock() {
        {
            std::lock_guard lock(mu);
            release.store(true, std::memory_order_release);
        }
        cv.notify_all();
    }
};

class BlockingRpmEc final : public cfc::IEc {
public:
    explicit BlockingRpmEc(std::shared_ptr<RpmBlockState> state) : state_(std::move(state)) {}
    ~BlockingRpmEc() override { state_->alive.store(false, std::memory_order_release); }

    bool init(std::string*) override { return true; }
    int set_speed(int fan, int percent) override {
        if (fan != 1 && fan != 2)
            return -1;
        state_->speed[fan - 1].store(percent, std::memory_order_release);
        state_->speed_calls.fetch_add(1);
        return 0;
    }
    int set_auto(int) override {
        state_->auto_calls.fetch_add(1);
        return 0;
    }
    bool read_rpms(int* fan1_rpm, int* fan2_rpm) override {
        if (!fan1_rpm || !fan2_rpm)
            return false;
        const int call = state_->rpm_calls.fetch_add(1) + 1;
        if (state_->should_block(call)) {
            state_->block_now();
            *fan1_rpm = 111; // stale values from the blocked call
            *fan2_rpm = 222;
            return true;
        }
        *fan1_rpm = 3333;
        *fan2_rpm = 4444;
        return true;
    }
    const char* backend() const override { return "blocking-rpm"; }

private:
    std::shared_ptr<RpmBlockState> state_;
};

cfc::Curves make_blocking_test_curves(bool show_rpm, bool show_power) {
    auto curves = cfc::default_curves();
    curves.interval_sec = 1;
    curves.transition_c = 0;
    curves.up_confirm_sec = 0; // isolated-aux tests want the raw target immediately
    curves.rate_limit = false;
    curves.tick_ms = 50;
    curves.show_rpm = show_rpm;
    curves.show_power = show_power;
    curves.cpu.points = {{0, 30}, {100, 80}};
    curves.gpu.points = {{0, 40}, {100, 80}};
    return curves;
}

bool check_cpu_control_during_block(cfc::Control& control, FakeEc& ec,
                                    const cfc::Curves& curves, std::atomic<int>& cpu_temp,
                                    const char* label, long long& temp_ms, long long& fan_ms) {
    const int expected_target = curves.cpu.speed_at(80);
    const auto started = Clock::now();
    cpu_temp.store(80, std::memory_order_release);
    const bool temp_ok = wait_until(
        [&] { return control.snapshot().fans[0].temp == 80; }, 2400ms);
    temp_ms = std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - started).count();
    const bool fan_ok =
        wait_until([&] { return ec.speed(1) == expected_target; }, 2400ms);
    fan_ms = std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - started).count();
    if (!temp_ok || !fan_ok)
        std::printf("[FAIL detail] %s temp_ok=%d fan_ok=%d temp=%d speed=%d expected=%d\n",
                    label, temp_ok ? 1 : 0, fan_ok ? 1 : 0, control.snapshot().fans[0].temp,
                    ec.speed(1), expected_target);
    return temp_ok && fan_ok;
}

void test_aux_energy_block_does_not_stall_cpu_control() {
    const auto cfg = make_config(200);
    auto curves = make_blocking_test_curves(false, true);
    auto state = std::make_shared<BlockingAuxState>();
    state->channel.store(1);
    state->block_on_call.store(1);
    state->presence.store(0);
    auto timed = cfc::make_timed_sensors(std::make_unique<BlockingAuxSensors>(state),
                                         std::chrono::milliseconds(1200), false);
    FakeEc ec;
    std::string err;
    check(timed->open(&err), "P1-1 energy block: timed sensors open");
    cfc::Control control(cfg, ec, *timed, &curves);
    check(control.probe(&err), "P1-1 energy block: probe succeeds");
    control.start(true);
    const bool entered = wait_until([&] { return state->entered.load(); }, 1500ms);
    check(entered, "P1-1 energy block: energy read entered the blocking call");
    const auto block_started = Clock::now();
    long long temp_ms = 0;
    long long fan_ms = 0;
    const bool cpu_ok =
        check_cpu_control_during_block(control, ec, curves, state->cpu_temp,
                                       "P1-1 energy", temp_ms, fan_ms);
    const std::uint64_t seq_start = control.snapshot_sequence();
    bool seq_advanced = false;
    while (std::chrono::steady_clock::now() - block_started < std::chrono::milliseconds(5300)) {
        if (control.snapshot_sequence() >= seq_start + 3)
            seq_advanced = true;
        std::this_thread::sleep_for(30ms);
    }
    const auto blocked_ms =
        std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - block_started).count();
    const auto snap = control.snapshot();
    std::printf("[perf] aux_block=energy blocked_ms=%lld cpu_update_ms=%lld fan_update_ms=%lld "
                "snapshot_seq_delta=%llu\n",
                static_cast<long long>(blocked_ms), temp_ms, fan_ms,
                static_cast<unsigned long long>(control.snapshot_sequence() - seq_start));
    check(cpu_ok && temp_ms < 2200 && fan_ms < 2200,
          "P1-1 energy block: CPU temperature and CPU fan target still update promptly");
    check(seq_advanced && seq_start > 0 && !control.halted() && !snap.cpu_temp_fault &&
              !snap.sensor_unresponsive && snap.fans[0].temp == 80,
          "P1-1 energy block: snapshot publishing continues while energy is blocked");
    state->unblock();
    const int calls_before_release = state->energy_calls.load();
    const bool recovered = wait_until(
        [&] {
            const auto s = control.snapshot();
            return s.fans[0].avg_power > 0.0 && state->energy_calls.load() >= 3;
        },
        6500ms);
    check(recovered && calls_before_release == 1 && !control.halted(),
          "P1-1 energy block: power display recovers and updates after the blocked read returns");
    control.stop();
}

void test_aux_gpu_meter_block_does_not_stall_cpu_control() {
    const auto cfg = make_config(200);
    auto curves = make_blocking_test_curves(false, false);
    auto state = std::make_shared<BlockingAuxState>();
    state->channel.store(2);
    state->block_on_call.store(2); // call 1 succeeds and primes the cache; call 2 blocks
    state->presence.store(1);
    state->gpu_util.store(100);
    state->gpu_initial.store(60);
    state->gpu_recovered.store(67);
    state->stale_gpu_temp.store(99);
    auto timed = cfc::make_timed_sensors(std::make_unique<BlockingAuxSensors>(state),
                                         std::chrono::milliseconds(1200), false);
    FakeEc ec;
    std::string err;
    check(timed->open(&err), "P1-1 gpu meter block: timed sensors open");
    cfc::Control control(cfg, ec, *timed, &curves);
    check(control.probe(&err), "P1-1 gpu meter block: probe succeeds");
    control.start(true);
    const bool entered = wait_until([&] { return state->entered.load(); }, 4000ms);
    check(entered, "P1-1 gpu meter block: second GPU meter read entered the blocking call");
    const bool primed = wait_until(
        [&] {
            const auto s = control.snapshot();
            return s.fans[1].temp == 60 && s.gpu_mode;
        },
        1500ms);
    check(primed, "P1-1 gpu meter block: cached fresh GPU temperature primed before the block");
    const auto block_started = Clock::now();
    long long temp_ms = 0;
    long long fan_ms = 0;
    const bool cpu_ok =
        check_cpu_control_during_block(control, ec, curves, state->cpu_temp,
                                       "P1-1 gpu meter", temp_ms, fan_ms);
    const std::uint64_t seq_start = control.snapshot_sequence();
    bool seq_advanced = false;
    bool saw_stale = false;
    bool saw_cached_while_blocked = true;
    while (std::chrono::steady_clock::now() - block_started < std::chrono::milliseconds(5300)) {
        const auto s = control.snapshot();
        if (control.snapshot_sequence() >= seq_start + 3)
            seq_advanced = true;
        if (s.fans[1].temp == 99)
            saw_stale = true;
        if (s.fans[1].temp != 60 || !s.gpu_mode)
            saw_cached_while_blocked = false;
        std::this_thread::sleep_for(25ms);
    }
    const auto blocked_ms =
        std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - block_started).count();
    std::printf("[perf] aux_block=gpu_meter blocked_ms=%lld cpu_update_ms=%lld fan_update_ms=%lld\n",
                static_cast<long long>(blocked_ms), temp_ms, fan_ms);
    check(cpu_ok && temp_ms < 2200 && fan_ms < 2200,
          "P1-1 gpu meter block: CPU temperature and CPU fan target still update promptly");
    check(seq_advanced && saw_cached_while_blocked && !saw_stale && !control.halted(),
          "P1-1 gpu meter block: fresh cached GPU data is used with timestamp, snapshot keeps publishing");
    state->unblock();
    bool recovered = false;
    bool saw_stale_after_release = false;
    const bool recovery_checked = wait_until(
        [&] {
            const auto s = control.snapshot();
            if (s.fans[1].temp == 99)
                saw_stale_after_release = true;
            if (s.fans[1].temp == 67 && s.gpu_mode && !s.gpu_temp_fault &&
                !s.fans[1].conservative_full) {
                recovered = true;
                return true;
            }
            return false;
        },
        6000ms);
    // Keep watching briefly for a late stale write to ever surface.
    const auto watch_until = Clock::now() + std::chrono::milliseconds(400);
    while (Clock::now() < watch_until) {
        if (control.snapshot().fans[1].temp == 99)
            saw_stale_after_release = true;
        std::this_thread::sleep_for(20ms);
    }
    check(recovery_checked && recovered && !saw_stale_after_release,
          "P1-1 gpu meter block: fresh reading updates after recovery and stale old result never overwrites it");
    control.stop();
}

void test_aux_gpu_clients_block_does_not_stall_cpu_control() {
    auto cfg = make_config(200);
    cfg.gpu_detect.enabled = true;
    cfg.gpu_detect.delay_ms = 30000;
    cfg.gpu_detect.sleep_temp = 70;
    auto curves = make_blocking_test_curves(false, false);
    auto state = std::make_shared<BlockingAuxState>();
    state->channel.store(3);
    state->block_on_call.store(1);
    state->presence.store(1);
    state->gpu_util.store(0);
    state->gpu_initial.store(60);
    state->gpu_recovered.store(60);
    auto timed = cfc::make_timed_sensors(std::make_unique<BlockingAuxSensors>(state),
                                         std::chrono::milliseconds(1200), false);
    FakeEc ec;
    std::string err;
    check(timed->open(&err), "P1-1 gpu clients block: timed sensors open");
    cfc::Control control(cfg, ec, *timed, &curves);
    check(control.probe(&err), "P1-1 gpu clients block: probe succeeds");
    control.start(true);
    const bool entered = wait_until([&] { return state->entered.load(); }, 4500ms);
    check(entered, "P1-1 gpu clients block: GPU process query entered the blocking call");
    const auto block_started = Clock::now();
    long long temp_ms = 0;
    long long fan_ms = 0;
    const bool cpu_ok =
        check_cpu_control_during_block(control, ec, curves, state->cpu_temp,
                                       "P1-1 gpu clients", temp_ms, fan_ms);
    const std::uint64_t seq_start = control.snapshot_sequence();
    bool seq_advanced = false;
    bool gpu_mode_stayed = true;
    bool saw_stale_idle_pause = false;
    while (std::chrono::steady_clock::now() - block_started < std::chrono::milliseconds(5300)) {
        const auto s = control.snapshot();
        if (control.snapshot_sequence() >= seq_start + 3)
            seq_advanced = true;
        if (!s.gpu_mode || s.fans[1].temp != 60)
            gpu_mode_stayed = false;
        if (!s.gpu_mode && s.fans[1].temp == 60)
            saw_stale_idle_pause = true;
        std::this_thread::sleep_for(25ms);
    }
    const auto blocked_ms =
        std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - block_started).count();
    std::printf("[perf] aux_block=gpu_clients blocked_ms=%lld cpu_update_ms=%lld fan_update_ms=%lld\n",
                static_cast<long long>(blocked_ms), temp_ms, fan_ms);
    check(cpu_ok && temp_ms < 2200 && fan_ms < 2200,
          "P1-1 gpu clients block: CPU temperature and CPU fan target still update promptly");
    check(seq_advanced && gpu_mode_stayed && !saw_stale_idle_pause && !control.halted(),
          "P1-1 gpu clients block: stale idle result does not pause GPU metering; snapshot keeps publishing");
    state->unblock();
    const bool recovered = wait_until(
        [&] {
            const auto s = control.snapshot();
            return state->gpu_clients_calls.load() >= 2 && s.gpu_mode && !s.gpu_temp_fault &&
                   !s.sensor_unresponsive;
        },
        8500ms);
    check(recovered && state->gpu_clients_calls.load() >= 2 && !control.halted(),
          "P1-1 gpu clients block: process query recovers and GPU mode stays active (no stale idle pause)");
    control.stop();
}

void test_aux_rpm_block_does_not_stall_cpu_control() {
    const auto cfg = make_config(200);
    auto curves = make_blocking_test_curves(true, false);
    auto state = std::make_shared<RpmBlockState>();
    state->block_on_call.store(1);
    auto timed = cfc::make_timed_ec(std::make_unique<BlockingRpmEc>(state),
                                    std::chrono::milliseconds(1200));
    std::string err;
    check(timed->init(&err), "P1-1 rpm block: timed EC init succeeds");
    FakeSensors sensors;
    sensors.gpu_is_present = false;
    cfc::Control control(cfg, *timed, sensors, &curves);
    check(control.probe(&err), "P1-1 rpm block: probe succeeds");
    control.start(true);
    const bool entered = wait_until([&] { return state->entered.load(); }, 2000ms);
    check(entered, "P1-1 rpm block: RPM read entered the blocking call");
    const auto block_started = Clock::now();
    const int expected_target = curves.cpu.speed_at(80);
    const auto started = Clock::now();
    sensors.cpu_temp.store(80);
    const bool temp_ok = wait_until([&] { return control.snapshot().fans[0].temp == 80; }, 2400ms);
    const long long temp_ms =
        std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - started).count();
    const bool fan_ok = wait_until(
        [&] {
            return state->speed[0].load(std::memory_order_acquire) == expected_target;
        },
        2400ms);
    const long long fan_ms =
        std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - started).count();
    const std::uint64_t seq_start = control.snapshot_sequence();
    bool seq_advanced = false;
    bool saw_stale_rpm = false;
    while (std::chrono::steady_clock::now() - block_started < std::chrono::milliseconds(5300)) {
        const auto s = control.snapshot();
        if (control.snapshot_sequence() >= seq_start + 3)
            seq_advanced = true;
        if (s.fans[0].rpm == 111 || s.fans[1].rpm == 222)
            saw_stale_rpm = true;
        std::this_thread::sleep_for(25ms);
    }
    const auto blocked_ms =
        std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - block_started).count();
    std::printf("[perf] aux_block=rpm blocked_ms=%lld cpu_update_ms=%lld fan_update_ms=%lld\n",
                static_cast<long long>(blocked_ms), temp_ms, fan_ms);
    check(temp_ok && fan_ok && temp_ms < 2200 && fan_ms < 2200,
          "P1-1 rpm block: CPU temperature and CPU fan target still update promptly");
    check(seq_advanced && !control.halted() && !control.snapshot().ec_unresponsive &&
              state->speed_calls.load() > 0,
          "P1-1 rpm block: snapshot keeps publishing and EC writes continue while RPM blocks");
    state->unblock();
    bool recovered = false;
    bool saw_stale_rpm_after = false;
    const bool recovery_checked = wait_until(
        [&] {
            const auto s = control.snapshot();
            if (s.fans[0].rpm == 111 || s.fans[1].rpm == 222)
                saw_stale_rpm_after = true;
            if (s.fans[0].rpm == 3333 && s.fans[1].rpm == 4444) {
                recovered = true;
                return true;
            }
            return false;
        },
        5000ms);
    const auto watch_until = Clock::now() + std::chrono::milliseconds(400);
    while (Clock::now() < watch_until) {
        const auto s = control.snapshot();
        if (s.fans[0].rpm == 111 || s.fans[1].rpm == 222)
            saw_stale_rpm_after = true;
        std::this_thread::sleep_for(20ms);
    }
    check(recovery_checked && recovered && !saw_stale_rpm && !saw_stale_rpm_after &&
              !timed->unresponsive() && !control.halted(),
          "P1-1 rpm block: RPM recovers without tripping EC timeout latch; old result never overwrites new");
    control.stop();
}

void test_aux_block_lifecycle_stop_start_reload_destroy() {
    const auto cfg = make_config(200);
    {
        auto curves = make_blocking_test_curves(false, true);
        auto state = std::make_shared<BlockingAuxState>();
        state->channel.store(1);
        state->block_on_call.store(1);
        state->presence.store(0);
        auto timed = cfc::make_timed_sensors(std::make_unique<BlockingAuxSensors>(state),
                                             std::chrono::milliseconds(300), false);
        FakeEc ec;
        std::string err;
        check(timed->open(&err), "P1-1 lifecycle: timed sensors open");
        {
            cfc::Control control(cfg, ec, *timed, &curves);
            check(control.probe(&err), "P1-1 lifecycle: probe succeeds");
            control.start(true);
            const bool entered = wait_until([&] { return state->entered.load(); }, 1500ms);
            const auto stop1_started = Clock::now();
            control.stop();
            const auto stop1_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                                      Clock::now() - stop1_started)
                                      .count();
            state->cpu_temp.store(70, std::memory_order_release);
            control.start(true);
            const bool restarted = wait_until(
                [&] { return control.snapshot().fans[0].temp == 70; }, 1200ms);
            const auto stop2_started = Clock::now();
            control.stop();
            const auto stop2_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                                      Clock::now() - stop2_started)
                                      .count();
            check(entered && restarted && stop1_ms < 500 && stop2_ms < 500,
                  "P1-1 lifecycle: stop and restart remain prompt while an auxiliary read is blocked");
        }
        const auto destroy_started = Clock::now();
        timed.reset();
        const auto destroy_ms =
            std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - destroy_started)
                .count();
        check(destroy_ms < 500 && state->alive.load(),
              "P1-1 lifecycle: destroying the sensor wrapper does not block or free the backend in use");
        // A fresh Reload-style instance works independently while the old call is stuck.
        auto fresh_state = std::make_shared<BlockingAuxState>();
        fresh_state->presence.store(0);
        auto fresh = cfc::make_timed_sensors(std::make_unique<BlockingAuxSensors>(fresh_state),
                                             std::chrono::milliseconds(300), false);
        FakeEc fresh_ec;
        std::string fresh_err;
        check(fresh->open(&fresh_err), "P1-1 lifecycle: fresh sensors open during old block");
        cfc::Control fresh_control(cfg, fresh_ec, *fresh, &curves);
        check(fresh_control.probe(&fresh_err), "P1-1 lifecycle: fresh probe succeeds");
        fresh_control.start(true);
        const bool fresh_ok = wait_until(
            [&] { return fresh_control.snapshot().fans[0].temp == 50; }, 1200ms);
        fresh_control.stop();
        check(fresh_ok, "P1-1 lifecycle: reload/start works while the old blocked call is still stuck");
        fresh.reset();
        state->unblock();
        const bool freed = wait_until(
            [&] { return !state->alive.load(std::memory_order_acquire); }, 2500ms);
        check(freed && state->saw_alive_after_release.load(),
              "P1-1 lifecycle: blocked sensor call returns to a live backend, then releases it");
    }
    {
        auto curves = make_blocking_test_curves(true, false);
        auto state = std::make_shared<RpmBlockState>();
        state->block_on_call.store(1);
        auto timed = cfc::make_timed_ec(std::make_unique<BlockingRpmEc>(state),
                                        std::chrono::milliseconds(300));
        std::string err;
        check(timed->init(&err), "P1-1 lifecycle rpm: timed EC init succeeds");
        {
            FakeSensors sensors;
            sensors.gpu_is_present = false;
            cfc::Control control(cfg, *timed, sensors, &curves);
            check(control.probe(&err), "P1-1 lifecycle rpm: probe succeeds");
            control.start(true);
            const bool entered = wait_until([&] { return state->entered.load(); }, 1500ms);
            const auto stop_started = Clock::now();
            control.stop();
            const auto stop_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                                     Clock::now() - stop_started)
                                     .count();
            check(entered && stop_ms < 500,
                  "P1-1 lifecycle rpm: Control::stop stays prompt while RPM worker is blocked");
        }
        const auto destroy_started = Clock::now();
        timed.reset();
        const auto destroy_ms =
            std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - destroy_started)
                .count();
        check(destroy_ms < 500 && state->alive.load(),
              "P1-1 lifecycle rpm: destroying TimedEc does not block or free the blocked backend");
        state->unblock();
        const bool freed = wait_until(
            [&] { return !state->alive.load(std::memory_order_acquire); }, 2500ms);
        check(freed && state->saw_alive_after_release.load(),
              "P1-1 lifecycle rpm: blocked RPM call returns to a live backend, then releases it");
    }
}

void finish_fake_wmi_session(FakeWmiNative& native, std::unique_ptr<cfc::IEc>& ec) {
    fake_wmi_release_block(native);
    wait_until([&] { return fake_wmi_worker_idle(native); }, 2500ms);
    // A call that queued behind the blocked method may start right after the
    // block is released; let it run and finish while the fake is still live.
    std::this_thread::sleep_for(std::chrono::milliseconds(60));
    wait_until([&] { return fake_wmi_worker_idle(native); }, 2500ms);
    if (cfc::wmi::unresponsive())
        wait_until([&] { return cfc::wmi::try_recover_session(); }, 2500ms);
    ec.reset();
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
    uninstall_fake_wmi_native();
}

// P1 (problem 1): WMI method 0x0C shares the single WMI supervisor and
// caller_mu with fan control (0x63/0x64/0x68/0x69). The production WMI backend
// must therefore never poll RPM: sync read_rpms / async start_read_rpms report
// unavailable without calling 0x0C, duty writes stay prompt and byte-for-byte
// identical to hiding RPM, Control shows rpm=-1 ("--"), and it never latches an
// EC fault or halts while 0x0C would block.
void test_wmi_rpm_capability_isolated_from_control_transport() {
    uninstall_fake_wmi_native();
    {
        FakeWmiNative native;
        FakeWmiNative::current() = &native;
        native.reflect_written_duty = true;
        install_fake_wmi_native();
        fake_wmi_set_block(native, 0x0C);
        std::string err;
        auto raw = cfc::make_wmi_ec();
        check(raw && raw->init(&err), "P1-1 WMI RPM: production WmiEc init succeeds");
        auto timed = cfc::make_timed_ec(std::move(raw), 1200ms);
        check(timed && timed->init(&err), "P1-1 WMI RPM: timed wrapper init succeeds");
        auto* async = dynamic_cast<cfc::IAsyncRpmEc*>(timed.get());
        check(async != nullptr, "P1-1 WMI RPM: timed wrapper exposes async RPM channel");
        cfc::AsyncRpmStart start_res = cfc::AsyncRpmStart::Started;
        if (async)
            start_res = async->start_read_rpms();
        std::this_thread::sleep_for(std::chrono::milliseconds(120));
        const int calls_0c = fake_wmi_method_calls(native, 0x0C);
        check(start_res == cfc::AsyncRpmStart::Unavailable && calls_0c == 0 &&
                  !cfc::wmi::unresponsive(),
              "P1-1 WMI RPM: async RPM start reports Unavailable and never enters blocked 0x0C");

        const auto write_started = Clock::now();
        const int rc1 = timed->set_speed(1, 60);
        const auto write_ms =
            std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - write_started)
                .count();
        const bool quick_ok = rc1 == 0 && write_ms < 500 &&
                              fake_wmi_method_calls(native, 0x68) >= 1 &&
                              !cfc::wmi::unresponsive();
        std::printf("[perf] p1_wmi_rpm phase=async_during_blocked_0x0c write_ms=%lld rc1=%d "
                    "calls_0x0c=%d\n",
                    static_cast<long long>(write_ms), rc1, calls_0c);
        check(quick_ok,
              "P1-1 WMI RPM: duty write 0x68 reaches the BIOS promptly while 0x0C would block");
        std::vector<std::uint32_t> seq_with_rpm;
        bool with_rpm_seq_ok = false;
        if (quick_ok) {
            const int rc2 = timed->set_speed(2, 70);
            seq_with_rpm = fake_wmi_duty_args(native);
            const std::uint32_t want1 = 153u | (40u << 8) | (40u << 16) | (40u << 24);
            const std::uint32_t want2 = 153u | (178u << 8) | (178u << 16) | (178u << 24);
            with_rpm_seq_ok = rc2 == 0 && seq_with_rpm.size() == 2 &&
                              seq_with_rpm[0] == want1 && seq_with_rpm[1] == want2;
            check(with_rpm_seq_ok,
                  "P1-1 WMI RPM: both fan duty writes use the production 0x68 path");
        }
        if (quick_ok) {
            auto curves = make_blocking_test_curves(true, false);
            const auto cfg = make_config(200);
            FakeSensors sensors;
            sensors.gpu_is_present = false;
            sensors.cpu_temp.store(80);
            cfc::Control control(cfg, *timed, sensors, &curves);
            const bool probed = control.probe(&err);
            control.start(true);
            const int expected_target = curves.cpu.speed_at(80);
            const bool sampled = wait_until(
                [&] { return probed && control.snapshot().fans[0].temp == 80; }, 1500ms);
            const bool target_written = wait_until(
                [&] {
                    const auto s = control.snapshot();
                    return s.fans[0].speed == expected_target &&
                           fake_wmi_method_calls(native, 0x68) >= 3;
                },
                2500ms);
            // Let WmiEc's readback watchdog run at least once (apply_delay 450 ms)
            // so a wrong claim would surface as a verify-mismatch latch.
            std::this_thread::sleep_for(std::chrono::milliseconds(800));
            const auto s = control.snapshot();
            const bool no_0c = fake_wmi_method_calls(native, 0x0C) == 0;
            const bool wmi_healthy = !cfc::wmi::unresponsive() && !timed->unresponsive();
            control.stop();
            const int a1 = timed->set_auto(1);
            const int a2 = timed->set_auto(2);
            const bool auto_ok = (a1 == 0 || a1 == cfc::kEcAutoInferred) &&
                                 (a2 == 0 || a2 == cfc::kEcAutoInferred);
            const bool auto_sent =
                fake_wmi_method_calls(native, 0x69) >= 2 && !cfc::wmi::unresponsive();
            const bool control_ok = sampled && target_written && no_0c && wmi_healthy &&
                                    s.fans[0].rpm == -1 && s.fans[1].rpm == -1 &&
                                    !s.ec_unresponsive && !control.halted() && auto_ok &&
                                    auto_sent;
            if (!control_ok) {
                std::printf("[FAIL detail] P1-1 WMI RPM control: sampled=%d target=%d no_0c=%d "
                            "healthy=%d rpm=%d/%d ec_unresp=%d halted=%d auto=%d/%d sent=%d\n",
                            sampled ? 1 : 0, target_written ? 1 : 0, no_0c ? 1 : 0,
                            wmi_healthy ? 1 : 0, s.fans[0].rpm, s.fans[1].rpm,
                            s.ec_unresponsive ? 1 : 0, control.halted() ? 1 : 0, a1, a2,
                            auto_sent ? 1 : 0);
            }
            check(control_ok,
                  "P1-1 WMI RPM: Control shows -- (rpm=-1), never latches EC fault, 0x68/0x69 work");
        }
        finish_fake_wmi_session(native, timed);

        if (quick_ok && with_rpm_seq_ok) {
            FakeWmiNative native2;
            FakeWmiNative::current() = &native2;
            native2.reflect_written_duty = true;
            install_fake_wmi_native();
            auto timed2 = cfc::make_timed_ec(cfc::make_wmi_ec(), 1200ms);
            const bool init2 = timed2 && timed2->init(&err);
            const int w1 = init2 ? timed2->set_speed(1, 60) : -1;
            const int w2 = w1 == 0 ? timed2->set_speed(2, 70) : -1;
            const auto seq_no_rpm = fake_wmi_duty_args(native2);
            const int calls_0c_no_rpm = fake_wmi_method_calls(native2, 0x0C);
            finish_fake_wmi_session(native2, timed2);
            check(init2 && w1 == 0 && w2 == 0 && calls_0c_no_rpm == 0 &&
                      seq_no_rpm == seq_with_rpm,
                  "P1-1 WMI RPM: hiding RPM produces the same 0x68 write count/duty sequence");
        }
    }
    {
        // Separate fresh session: the synchronous /probe-style read must also
        // be refused without touching 0x0C while the method is blocked.
        FakeWmiNative native;
        FakeWmiNative::current() = &native;
        native.reflect_written_duty = true;
        install_fake_wmi_native();
        fake_wmi_set_block(native, 0x0C);
        std::string err;
        auto raw = cfc::make_wmi_ec();
        check(raw && raw->init(&err), "P1-1 WMI RPM: sync probe WmiEc init succeeds");
        int sync1 = 123;
        int sync2 = 456;
        const auto sync_started = Clock::now();
        const bool sync_ok = raw && raw->read_rpms(&sync1, &sync2);
        const auto sync_ms =
            std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - sync_started)
                .count();
        std::printf("[perf] p1_wmi_rpm phase=sync_read_rpms sync_ms=%lld ok=%d rpm=%d/%d "
                    "calls_0x0c=%d\n",
                    static_cast<long long>(sync_ms), sync_ok ? 1 : 0, sync1, sync2,
                    fake_wmi_method_calls(native, 0x0C));
        check(!sync_ok && sync1 == -1 && sync2 == -1 &&
                  fake_wmi_method_calls(native, 0x0C) == 0 && !cfc::wmi::unresponsive(),
              "P1-1 WMI RPM: sync read_rpms is unavailable (-1/-1) without calling WMI 0x0C");
        finish_fake_wmi_session(native, raw);
    }
    uninstall_fake_wmi_native();
}

// P1 regression guard: real control writes (0x68) must remain conservative. A
// blocked 0x68 still expires the 3 s native deadline, latches WmiEc's timeout,
// and drives Control into ec_unresponsive/halted instead of being hidden.
void test_wmi_control_timeout_still_latches_conservatively() {
    uninstall_fake_wmi_native();
    {
        FakeWmiNative native;
        FakeWmiNative::current() = &native;
        native.reflect_written_duty = true;
        install_fake_wmi_native();
        fake_wmi_set_block(native, 0x68);
        auto raw = cfc::make_wmi_ec();
        std::string err;
        check(raw && raw->init(&err), "P1-1 WMI control timeout: WmiEc init succeeds");
        const auto started = Clock::now();
        const int rc = raw ? raw->set_speed(1, 60) : 0;
        const auto elapsed =
            std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - started).count();
        check(rc != 0 && elapsed >= 2800 && elapsed < 4800,
              "P1-1 WMI control timeout: blocked 0x68 hits the 3 s native deadline and fails");
        check(raw && raw->unresponsive() && raw->fault_kind() == cfc::EcFault::Timeout &&
                  cfc::wmi::unresponsive() && fake_wmi_method_calls(native, 0x68) == 1,
              "P1-1 WMI control timeout: duty-write timeout still latches WMI timeout conservatively");
        finish_fake_wmi_session(native, raw);
    }
    {
        FakeWmiNative native;
        FakeWmiNative::current() = &native;
        native.reflect_written_duty = true;
        install_fake_wmi_native();
        fake_wmi_set_block(native, 0x68);
        auto timed = cfc::make_timed_ec(cfc::make_wmi_ec());
        std::string err;
        check(timed && timed->init(&err), "P1-1 WMI control timeout: timed WMI init succeeds");
        auto curves = make_blocking_test_curves(true, false);
        const auto cfg = make_config(200);
        FakeSensors sensors;
        sensors.gpu_is_present = false;
        cfc::Control control(cfg, *timed, sensors, &curves);
        check(control.probe(&err), "P1-1 WMI control timeout: probe succeeds");
        control.start(true);
        const bool latched = wait_until(
            [&] {
                const auto s = control.snapshot();
                return s.ec_unresponsive && control.halted();
            },
            5000ms);
        const auto s = control.snapshot();
        check(latched && s.ec_unresponsive && s.ec_fault_reason == cfc::EcFault::Timeout &&
                  control.halted(),
              "P1-1 WMI control timeout: real 0x68 timeout still halts Control as EC timeout");
        const auto stop_started = Clock::now();
        control.stop();
        const auto stop_ms =
            std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - stop_started)
                .count();
        check(stop_ms < 1500, "P1-1 WMI control timeout: stop returns promptly after the fault");
        finish_fake_wmi_session(native, timed);
    }
    uninstall_fake_wmi_native();
}

// P1 regression guard: a backend with a genuinely isolated RPM channel keeps
// its async and sync RPM behavior unchanged.
void test_non_wmi_rpm_capability_is_unchanged() {
    auto state = std::make_shared<RpmBlockState>();
    state->block_on_call.store(0);
    auto timed = cfc::make_timed_ec(std::make_unique<BlockingRpmEc>(state), 400ms);
    std::string err;
    check(timed && timed->init(&err), "P1-1 non-WMI RPM: timed fake init succeeds");
    auto* async = dynamic_cast<cfc::IAsyncRpmEc*>(timed.get());
    check(async != nullptr && async->start_read_rpms() == cfc::AsyncRpmStart::Started,
          "P1-1 non-WMI RPM: isolated RPM channel still starts async polling");
    int r1 = -1;
    int r2 = -1;
    const bool got = async && wait_until(
        [&] { return async->poll_read_rpms(&r1, &r2) == cfc::AsyncRpmPoll::Ok; }, 1000ms);
    check(got && r1 == 3333 && r2 == 4444 && !timed->unresponsive(),
          "P1-1 non-WMI RPM: async RPM results still flow unchanged");
    int s1 = 0;
    int s2 = 0;
    check(timed->read_rpms(&s1, &s2) && s1 == 3333 && s2 == 4444,
          "P1-1 non-WMI RPM: sync read_rpms still returns values on a non-WMI backend");
    timed.reset();
}

} // namespace

int main(int argc, char** argv) {
    if (argc == 2 && std::strcmp(argv[1], "--cfc-test-sleep") == 0) {
        ::Sleep(20000);
        return 0;
    }
    const auto dir = std::filesystem::temp_directory_path() / "cfc_control_tests";
    std::error_code ec;
    std::filesystem::create_directories(dir, ec);
    cfc::init_log((dir / "control_tests.log").string());
    cfc::set_level(cfc::Level::Norm);

    test_sampler_stop_is_prompt();
    test_rpm_reads_follow_display_setting();
    test_gpu_process_queries_are_throttled();
    test_curve_ramp_continues_until_target();
    test_curve_upward_confirmation_ignores_short_spikes();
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
    if (!std::getenv("CFC_SKIP_SCREENSHOT_TESTS"))
        test_screenshot_capture_and_failure_paths();
    else
        std::printf("[skip] live desktop screenshot tests (CFC_SKIP_SCREENSHOT_TESTS)\n");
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
    test_async_gpu_startup_pauses_ec_until_temperature_ready();
    test_async_gpu_startup_failure_falls_back_to_conservative_guard();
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
    test_wmi_continuous_writes_are_checked();
    test_timed_wmi_grouped_writes();
    test_wmi_ec_delayed_apply_and_transient_readback_do_not_latch();
    test_wmi_ec_readback_and_write_failures_latch_their_reason();
    test_wmi_set_auto_retry_never_reports_unconfirmed_as_success();
    test_wmi_set_auto_direct_mode_field_and_conservative_states();
    test_wmi_set_auto_normal_paths_are_unchanged();
    test_unconfirmed_auto_is_reported_and_never_a_hard_failure();
    test_inferred_auto_is_not_retried_or_claimed_confirmed();
    test_wmi_timeout_is_classified_as_timeout_not_readback_failure();
    test_wmi_dual_fan_group_writes_are_coalesced();
    test_wmi_coalescing_preserves_control_ramp_limits();
    test_dchu_fan_mode_handoff_state_machine();
    test_dchu_fan_mode_release_retries_and_error_states();
    test_wmi_init_failure_is_retryable_and_releases_resources();
    test_msr_channels_isolate_blocked_aux_and_serialize_critical();
    test_msr_timed_sensors_stuck_aux_and_reload_isolation();
    test_cpu_auto_core_scan_cache_and_hot_refresh();
    test_cpu_auto_core_scan_dynamic_ttl_policy();
    test_cpu_auto_core_scan_scale_by_logical_processors();
    test_first_start_samples_immediately_and_start_is_idempotent();
    test_first_start_failure_enters_safe_fault_policy();
    test_first_start_hardware_read_runs_off_caller_thread();
    test_engine_first_start_and_reload_sample_immediately();
    test_ui_retry_waiting_pause_and_supersede_rules();
    test_control_snapshot_carries_ec_fault_reason();
    test_aux_energy_block_does_not_stall_cpu_control();
    test_aux_gpu_meter_block_does_not_stall_cpu_control();
    test_aux_gpu_clients_block_does_not_stall_cpu_control();
    test_aux_rpm_block_does_not_stall_cpu_control();
    test_aux_block_lifecycle_stop_start_reload_destroy();
    test_wmi_rpm_capability_isolated_from_control_transport();
    test_wmi_control_timeout_still_latches_conservatively();
    test_non_wmi_rpm_capability_is_unchanged();

    std::printf("\n%s (%d failure%s)\n", g_failures == 0 ? "PASS" : "FAIL", g_failures,
                g_failures == 1 ? "" : "s");
    return g_failures == 0 ? 0 : 1;
}
