// Integration tests for Control's scheduling, RPM gating and GPU process-query
// throttle. No hardware or driver is touched: the backends are small fakes.
#include "control.hpp"
#include "log.hpp"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <filesystem>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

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
        speed_[fan - 1] = percent;
        history_[fan - 1].push_back(percent);
        ++set_calls_[fan - 1];
        cv_.notify_all();
        return 0;
    }

    int set_auto(int fan) override {
        if (fan != 1 && fan != 2)
            return -1;
        std::lock_guard lock(mu_);
        auto_[fan - 1] = true;
        return 0;
    }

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

private:
    mutable std::mutex mu_;
    std::condition_variable cv_;
    int speed_[2] = {20, 20};
    int set_calls_[2] = {0, 0};
    bool auto_[2] = {true, true};
    std::vector<int> history_[2];
};

class FakeSensors final : public cfc::ISensors {
public:
    bool open(std::string*) override { return true; }

    std::optional<int> cpu_temp_c() override {
        ++cpu_reads;
        return cpu_temp.load();
    }

    std::optional<std::uint64_t> cpu_energy_uj() override {
        return energy.fetch_add(2'000'000ULL) + 2'000'000ULL;
    }

    bool gpu_present() const override { return gpu_is_present.load(); }

    cfc::QueryStatus gpu_meter(cfc::GpuMeter* out) override {
        out->temp_c = 50;
        out->power_w = 20.0;
        out->util_pct = 0;
        return cfc::QueryStatus::Ok;
    }

    cfc::QueryStatus gpu_clients(const std::vector<std::string>&,
                                 cfc::GpuProcList* out) override {
        ++gpu_client_reads;
        out->names.clear();
        out->unidentified = false;
        // Keep the GPU active so this test observes query throttling, not the
        // idle-pause state transition that follows an empty process list.
        out->in_use = true;
        return cfc::QueryStatus::Ok;
    }

    std::atomic<int> cpu_temp{50};
    std::atomic<bool> gpu_is_present{false};
    std::atomic<int> cpu_reads{0};
    std::atomic<int> gpu_client_reads{0};
    std::atomic<std::uint64_t> energy{0};
};

cfc::Config make_config(int detect_interval_ms) {
    cfc::Config cfg;
    cfg.hw_detect_interval_ms = detect_interval_ms;
    cfg.cpu.target_temp = 70;
    cfg.cpu.temp_offset = 2;
    cfg.cpu.step = 3;
    cfg.cpu.max_speed = 100;
    cfg.cpu.interval_ms = 100;
    cfg.cpu.power_sample_count = 5;
    cfg.cpu.min_speed_list = {{1, 20}, {50, 40}};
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

    // Original control law, RPM hidden: the display switch must still win over
    // the old "always read outside curve mode" condition.
    {
        const auto cfg = make_config(200);
        auto curves = cfc::default_curves();
        curves.enabled = false;
        curves.show_rpm = false;
        curves.show_power = false;
        FakeEc ec;
        FakeSensors sensors;
        cfc::Control control(cfg, ec, sensors, &curves);
        std::string err;
        check(control.probe(&err), "probe for config-law RPM-hidden case");
        control.start();
        const bool sampled =
            wait_until([&] { return control.snapshot().fans[0].temp == 50; }, 2000ms);
        std::this_thread::sleep_for(250ms);
        check(sampled && ec.rpm_batches.load() == 0,
              "config-law mode with RPM hidden performs no RPM transactions");
        control.stop();
    }
}

void test_gpu_process_queries_are_throttled() {
    auto cfg = make_config(100);
    cfg.gpu_detect.enabled = true;
    cfg.gpu_detect.delay_ms = 30000;
    cfg.gpu_detect.sleep_temp = 60;
    auto curves = cfc::default_curves();
    curves.enabled = false;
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
    std::this_thread::sleep_for(500ms);
    check(queried && sensors.gpu_client_reads.load() == 1,
          "idle-GPU process list is queried once instead of every pre-5-s sample");
    check(control.snapshot().gpu_mode, "GPU meter path remains active while clients are in use");
    control.stop();
}

void test_curve_ramp_continues_until_target() {
    const auto cfg = make_config(200);
    auto curves = cfc::default_curves();
    curves.enabled = true;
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

    std::printf("\n%s (%d failure%s)\n", g_failures == 0 ? "PASS" : "FAIL", g_failures,
                g_failures == 1 ? "" : "s");
    return g_failures == 0 ? 0 : 1;
}
