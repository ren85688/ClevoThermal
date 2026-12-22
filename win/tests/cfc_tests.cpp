// Unit tests for the pieces that do not need a driver: the speed law and the
// configuration parser. Built and run by win\build-tests.ps1.
#include "config.hpp"
#include "config_util.hpp"
#include "control_law.hpp"
#include "curve.hpp"
#include "disk_cache.hpp"
#include "dts.hpp"
#include "fan_policy.hpp"
#include "log.hpp"
#include "platform.hpp"

#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <new>
#include <string>

namespace {
std::atomic<bool> g_count_allocations{false};
std::atomic<std::size_t> g_allocations{0};
} // namespace

// The only global allocation hooks in the test executable. They let the curve
// test prove that repeated interpolation calls allocate nothing, instead of
// relying on a proxy metric. Everything still goes through malloc/free.
void* operator new(std::size_t size) {
    if (g_count_allocations.load(std::memory_order_relaxed))
        g_allocations.fetch_add(1, std::memory_order_relaxed);
    if (void* p = std::malloc(size == 0 ? 1 : size))
        return p;
    throw std::bad_alloc();
}
void* operator new[](std::size_t size) { return ::operator new(size); }
void operator delete(void* p) noexcept { std::free(p); }
void operator delete[](void* p) noexcept { std::free(p); }
void operator delete(void* p, std::size_t) noexcept { std::free(p); }
void operator delete[](void* p, std::size_t) noexcept { std::free(p); }

namespace {

int g_failures = 0;

void check(bool ok, const char* what) {
    std::printf("%s %s\n", ok ? "[ ok ]" : "[FAIL]", what);
    if (!ok)
        g_failures++;
}

using cfc::lookup_min_speed;
using cfc::PowerHistory;
using cfc::slew_step;

bool curve_queries_do_not_allocate(const cfc::FanCurve& curve) {
    (void)curve.speed_at_f(57.25); // build the cache once
    g_allocations.store(0, std::memory_order_relaxed);
    g_count_allocations.store(true, std::memory_order_relaxed);
    double sum = 0.0;
    for (int i = 0; i < 1000; ++i)
        sum += curve.speed_at_f(30.0 + (i % 701) * 0.1);
    g_count_allocations.store(false, std::memory_order_relaxed);
    return sum > 0.0 && g_allocations.load(std::memory_order_relaxed) == 0;
}

void test_law() {
    const std::vector<std::pair<int, int>> table = {{1, 20}, {20, 25}, {40, 30}, {50, 40}};
    check(lookup_min_speed(table, 0.0) == 20, "below the first row uses the first speed");
    check(lookup_min_speed(table, 1.0) == 20, "exactly on the first row");
    check(lookup_min_speed(table, 19.9) == 20, "just below the second row");
    check(lookup_min_speed(table, 20.0) == 25, "on the second row");
    check(lookup_min_speed(table, 45.0) == 30, "between rows");
    check(lookup_min_speed(table, 1e9) == 40, "above the last row uses the last speed");

    PowerHistory hist;
    for (int i = 0; i < 10; i++)
        hist.push(i);
    check(hist.size() == 10, "ring history tracks the number of samples");
    check(std::fabs(hist.average_tail(5) - 7.0) < 1e-9, "average of the newest samples");
    check(std::fabs(hist.average_tail(2) - 8.5) < 1e-9, "average of a shorter tail");
    hist.clear();
    check(hist.size() == 0 && hist.average_tail(3) == 0.0,
          "cleared ring history averages to zero");
    for (int i = 0; i < static_cast<int>(cfc::kMaxPowerSamples) + 10; ++i)
        hist.push(i);
    check(hist.size() == cfc::kMaxPowerSamples, "ring history is capped at its fixed capacity");
    check(std::fabs(hist.average_tail(cfc::kMaxPowerSamples) - 69.5) < 1e-9,
          "wrapped history averages the newest full window");
    check(std::fabs(hist.average_tail(5) - 127.0) < 1e-9,
          "wrapped history keeps newest samples in order");

    // Curve-mode slew limiting: 60 %/s up, 20 %/s down.
    check(slew_step(20, 89, 60, 20, 1.0) == 80, "up rate 60 %/s over 1 s");
    check(slew_step(20, 89, 60, 20, 2.0) == 89, "2 s reaches the target");
    check(slew_step(89, 40, 60, 20, 1.0) == 69, "down rate 20 %/s over 1 s");
    check(slew_step(89, 40, 60, 20, 0.1) == 87, "short tick still moves at least 2%");
    check(slew_step(50, 50, 60, 20, 1.0) == 50, "steady state does not move");
}

void test_configuration_boundaries() {
    check(cfc::checked_int(100, 0, 100) == 100, "checked_int accepts its inclusive upper bound");
    check(!cfc::checked_int(101, 0, 100), "checked_int rejects one above the upper bound");
    check(!cfc::checked_int(INT64_MAX, 0, 150),
          "checked_int rejects a huge value before narrowing");
    check(!cfc::checked_int(INT64_MIN, -150, 150),
          "checked_int rejects a huge negative value before narrowing");

    cfc::disk::EnumerationPolicy policy;
    check(policy.due(1000, false), "initial disk enumeration is due");
    policy.note_attempt(1000);
    check(!policy.due(1000 + cfc::disk::kEmptyRetryMs - 1, false),
          "empty disk result is not enumerated again before the retry interval");
    check(policy.due(1000 + cfc::disk::kEmptyRetryMs, false),
          "empty disk result is retried after the retry interval");
    policy.note_attempt(2000);
    check(!policy.due(2000 + cfc::disk::kDeviceRefreshMs - 1, true),
          "known disks do not trigger full enumeration at sample frequency");
    check(policy.due(2000 + cfc::disk::kDeviceRefreshMs, true),
          "known disks are periodically rediscovered");
    policy.note_attempt(3000);
    policy.note_all_samples_failed();
    check(policy.due(3001, true), "all known disks failing allows an early rediscovery");
    policy.note_attempt(4000);
    check(!policy.due(4001, false),
          "an empty rediscovery returns to the low-frequency retry policy");
}

void write_file(const std::filesystem::path& p, const std::string& text) {
    std::ofstream f(p, std::ios::binary | std::ios::trunc);
    f << text;
}

void test_config(const std::filesystem::path& dir) {
    const auto good = dir / L"good.toml";
    std::error_code ec;
    std::filesystem::remove(good, ec);

    // Missing file: the embedded default must be materialized and accepted.
    auto cfg = cfc::load_config(good.string());
    check(cfg.has_value(), "missing config is created from the embedded default");
    check(std::filesystem::exists(good), "default config written to disk");
    if (cfg) {
        check(cfg->cpu.target_temp == 70, "default cpu.target_temp");
        check(cfg->gpu.target_temp == 70, "default gpu.target_temp");
        check(cfg->gpu_cpu_only.target_temp == 100, "default gpu_cpu_only.target_temp");
        check(cfg->hw_detect_interval_ms == 2000, "default hw_detect_interval");
        check(cfg->cpu_temp_source == "auto", "default cpu_temp_source");
        check(cfg->cpu.min_speed_list.size() == 4, "default min_speed_list size");
        check(cfg->gpu_detect.proc_exclude.size() == 2, "default gpu_proc_exclude");
    }

    const auto bad_order = dir / L"bad_order.toml";
    write_file(bad_order,
               "[general]\nlog_level=\"normal\"\nhw_detect_interval=1.0\n"
               "[gpu_detect]\ngpu_sleep_detect_enabled=false\ngpu_sleep_delay=30\n"
               "gpu_sleep_temp=60\ngpu_proc_exclude=[]\n"
               "[cpu]\nmin_speed_list=[[40,30],[20,25]]\npower_sample_count=5\n"
               "target_temp=70\ntarget_temp_offset=2\nctrl_step=3\nctrl_interval=1.0\n"
               "max_speed=100\n"
               "[gpu]\nmin_speed_list=[[1,20]]\npower_sample_count=5\ntarget_temp=70\n"
               "target_temp_offset=2\nctrl_step=2\nctrl_interval=1.0\nmax_speed=100\n"
               "[gpu_cpu_only]\nmin_speed_list=[[1,20]]\npower_sample_count=5\ntarget_temp=100\n"
               "target_temp_offset=2\nctrl_step=5\nctrl_interval=2.0\nmax_speed=100\n");
    check(!cfc::load_config(bad_order.string()).has_value(),
          "non-ascending min_speed_list is rejected");

    const auto bad_bool = dir / L"bad_bool.toml";
    write_file(bad_bool,
               "[general]\nlog_level=\"normal\"\nhw_detect_interval=1.0\n"
               "[gpu_detect]\ngpu_sleep_detect_enabled=2\ngpu_sleep_delay=30\n"
               "gpu_sleep_temp=60\ngpu_proc_exclude=[]\n"
               "[cpu]\nmin_speed_list=[[1,20]]\npower_sample_count=5\n"
               "target_temp=70\ntarget_temp_offset=2\nctrl_step=3\nctrl_interval=1.0\n"
               "max_speed=100\n"
               "[gpu]\nmin_speed_list=[[1,20]]\npower_sample_count=5\ntarget_temp=70\n"
               "target_temp_offset=2\nctrl_step=2\nctrl_interval=1.0\nmax_speed=100\n"
               "[gpu_cpu_only]\nmin_speed_list=[[1,20]]\npower_sample_count=5\ntarget_temp=100\n"
               "target_temp_offset=2\nctrl_step=5\nctrl_interval=2.0\nmax_speed=100\n");
    check(!cfc::load_config(bad_bool.string()).has_value(),
          "a non-boolean gpu_sleep_detect_enabled is rejected");

    const auto bad_syntax = dir / L"bad_syntax.toml";
    write_file(bad_syntax, "[general\nlog_level=");
    check(!cfc::load_config(bad_syntax.string()).has_value(), "a TOML syntax error is rejected");

    const auto core_source = dir / L"core_source.toml";
    std::string text;
    {
        std::ifstream in(good, std::ios::binary);
        text.assign(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
    }
    const auto pos = text.find("hw_detect_interval");
    text.insert(text.find('\n', pos) + 1, "cpu_temp_source=\"core\"\n");
    write_file(core_source, text);
    auto parsed = cfc::load_config(core_source.string());
    check(parsed.has_value() && parsed->cpu_temp_source == "core",
          "cpu_temp_source is read from config.toml");

    const auto too_many = dir / L"too_many_samples.toml";
    std::string oversized = text;
    const std::string sample_key = "power_sample_count=5";
    const auto sample_at = oversized.find(sample_key);
    check(sample_at != std::string::npos, "default config contains power_sample_count");
    if (sample_at != std::string::npos) {
        oversized.replace(sample_at, sample_key.size(),
                          "power_sample_count=" + std::to_string(cfc::kMaxPowerSamples + 1));
        write_file(too_many, oversized);
        check(!cfc::load_config(too_many.string()).has_value(),
              "power_sample_count above the hard limit is rejected before narrowing");
    }

    const auto rejects_replacement = [&](const char* what, const std::string& from,
                                         const std::string& to, const char* label) {
        const auto at = text.find(from);
        if (at == std::string::npos) {
            check(false, what);
            return;
        }
        std::string bad = text;
        bad.replace(at, from.size(), to);
        const auto path = dir / (std::string("bad_") + label + ".toml");
        write_file(path, bad);
        check(!cfc::load_config(path.string()).has_value(), what);
    };
    rejects_replacement("a huge target_temp_offset is rejected before narrowing",
                        "target_temp_offset=2", "target_temp_offset=9223372036854775807",
                        "offset_huge");
    rejects_replacement("a huge ctrl_step is rejected before narrowing", "ctrl_step=3",
                        "ctrl_step=9223372036854775807", "step_huge");
    rejects_replacement("a huge min_speed_list power is rejected before narrowing",
                        "min_speed_list=[[1,20],[20,25],[40,30],[50,40]]",
                        "min_speed_list=[[9223372036854775807,20]]", "floor_power_huge");
    rejects_replacement("an overly large ctrl_interval is rejected before millisecond conversion",
                        "ctrl_interval=1.0", "ctrl_interval=1e100", "ctrl_interval_huge");
    rejects_replacement("an overly large hw_detect_interval is rejected before conversion",
                        "hw_detect_interval=2.0", "hw_detect_interval=1e100",
                        "detect_interval_huge");
    rejects_replacement("a huge gpu_sleep_delay is rejected before millisecond multiplication",
                        "gpu_sleep_delay=30", "gpu_sleep_delay=9223372036854775807",
                        "gpu_delay_huge");
    rejects_replacement("a huge gpu_sleep_temp is rejected before narrowing",
                        "gpu_sleep_temp=60", "gpu_sleep_temp=9223372036854775807",
                        "gpu_temp_huge");
}

void test_curves(const std::filesystem::path& dir) {
    const cfc::Curves defaults = cfc::default_curves();
    check(defaults.enabled, "default curve is enabled");
    check(defaults.up_rate == 10 && defaults.down_rate == 10, "default slew rates");
    check(defaults.rate_limit, "rate limiting is on by default");
    check(defaults.tick_ms == 200, "default curve tick");
    check(defaults.transition_c == 3, "default transition temperature");
    check(!defaults.show_rpm && !defaults.show_power, "detail rows default to hidden");
    check(!defaults.fan_assist.enabled && !defaults.force_cooling.enabled,
          "Fan Assist and Force Cooling default to off");
    check(defaults.force_cooling.target_temp == 60,
          "Force Cooling defaults to the 60 C quick-cool target");
    check(defaults.cpu.safety_temp == 95, "CPU default safety temperature remains 95 C");
    check(defaults.gpu.safety_temp == 87, "GPU default safety temperature is 87 C");
    check(defaults.cpu.speed_at(0) == 8 && defaults.cpu.points.front().second == 8,
          "CPU default curve has an 8% minimum below 30 C");
    check(defaults.gpu.speed_at(0) == 8 && defaults.gpu.points.front().second == 8,
          "GPU default curve has an 8% minimum below 30 C");
    check(defaults.cpu.speed_at(30) == 8, "CPU default curve starts at 8% at 30 C");
    check(defaults.gpu.speed_at(30) == 8, "GPU default curve starts at 8% at 30 C");
    check(defaults.cpu.speed_at(45) == 15, "curve on the first table point");
    check(defaults.cpu.speed_at(50) == 20, "curve on a table point");
    check(defaults.cpu.speed_at(55) == 26, "curve on another table point");
    check(defaults.cpu.speed_at(200) == 100, "curve above the last point uses its speed");
    check(defaults.gpu.speed_at(87) == 100, "GPU default curve is 100% at 87 C");
    check(defaults.gpu.speed_at(90) == 100, "GPU default curve stays 100% above 87 C");
    check(defaults.gpu.speed_at(86) < 100, "GPU default curve is below 100% at 86 C");

    // Monotone cubic: passes through the points, stays monotone between them,
    // and a midpoint is close to the linear average (no overshoot).
    bool monotone = true;
    int prev = -1;
    for (int t = 30; t <= 100; t++) {
        const int v = defaults.cpu.speed_at(t);
        if (v < prev)
            monotone = false;
        prev = v;
    }
    check(monotone, "smooth curve is monotone from 30 to 100 C");
    const double mid = defaults.cpu.speed_at_f(47.5);
    check(mid > 15.0 && mid < 20.0, "cubic midpoint stays between the surrounding points");
    check(std::abs(defaults.cpu.speed_at_f(60) - 35.0) < 1e-6, "cubic curve passes through a point");
    check(curve_queries_do_not_allocate(defaults.cpu),
          "1000 repeated curve interpolations allocate no heap memory");

    const auto path = dir / L"curve.toml";
    cfc::Curves custom = defaults;
    custom.enabled = false;
    custom.interval_sec = 3;
    custom.transition_c = 4;
    custom.up_rate = 80;
    custom.down_rate = 30;
    custom.rate_limit = false;
    custom.tick_ms = 150;
    custom.show_rpm = true;
    custom.show_power = true;
    custom.fan_assist.enabled = true;
    custom.fan_assist.gpu_to_cpu = false;
    custom.fan_assist.cpu_temp_trigger = 83;
    custom.fan_assist.cpu_to_gpu_level3 = 12;
    custom.fan_assist.release_delay_ms = 7000;
    custom.force_cooling.enabled = true;
    custom.force_cooling.target_temp = 92;
    custom.cpu.points = {{35, 10}, {60, 40}, {80, 90}};
    custom.cpu.safety_temp = 95;
    custom.gpu.points = {{30, 0}, {70, 60}, {90, 100}};
    custom.gpu.safety_temp = 88;
    check(cfc::save_curves(path.string(), custom), "curve file is written");

    auto loaded = cfc::load_curves(path.string());
    check(loaded.has_value(), "curve file round-trips");
    if (loaded) {
        check(!loaded->enabled, "enabled flag round-trips");
        check(loaded->interval_sec == 3, "interval round-trips");
        check(loaded->transition_c == 4, "transition round-trips");
        check(loaded->up_rate == 80 && loaded->down_rate == 30, "slew rates round-trip");
        check(!loaded->rate_limit, "rate_limit round-trips");
        check(loaded->tick_ms == 150, "curve tick round-trips");
        check(loaded->show_rpm, "show_rpm round-trips with settings_version");
        check(loaded->show_power, "show_power round-trips with settings_version");
        check(loaded->cpu.points.size() == 3, "cpu point count round-trips");
        check(loaded->cpu.safety_temp == 95, "cpu safety temperature round-trips");
        check(loaded->gpu.safety_temp == 88, "gpu safety temperature round-trips");
        check(loaded->gpu.speed_at(70) == 60, "gpu curve interpolates after reload");
        check(loaded->fan_assist.enabled && !loaded->fan_assist.gpu_to_cpu,
              "Fan Assist switches round-trip");
        check(loaded->fan_assist.cpu_temp_trigger == 83 &&
                  loaded->fan_assist.cpu_to_gpu_level3 == 12 &&
                  loaded->fan_assist.release_delay_ms == 7000,
              "Fan Assist tuning round-trips");
        check(loaded->force_cooling.enabled && loaded->force_cooling.target_temp == 92,
              "Force Cooling single target round-trips");
    }

    // An old file (no settings_version) had the rows shown by default; the new
    // default is hidden, applied once on load.
    const auto legacy = dir / L"curve_legacy.toml";
    {
        std::ifstream in(path, std::ios::binary);
        std::string text{std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
        const auto pos = text.find("settings_version");
        if (pos != std::string::npos) {
            const auto end = text.find('\n', pos);
            text.erase(pos, end == std::string::npos ? std::string::npos : end - pos + 1);
        }
        write_file(legacy, text);
    }
    auto legacy_loaded = cfc::load_curves(legacy.string());
    check(legacy_loaded && !legacy_loaded->show_rpm && !legacy_loaded->show_power,
          "old curve.toml gets the hidden-by-default rows once");
    check(legacy_loaded && legacy_loaded->force_cooling.enabled &&
              legacy_loaded->force_cooling.target_temp == 60,
          "pre-v2.15 Force Cooling target migrates once to 60 C while keeping enabled");

    std::string raw_curve;
    {
        std::ifstream in(path, std::ios::binary);
        raw_curve.assign(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
    }
    const auto rejects_curve_replacement = [&](const char* what, const std::string& from,
                                               const std::string& to, const char* label) {
        const auto at = raw_curve.find(from);
        if (at == std::string::npos) {
            check(false, what);
            return;
        }
        std::string bad_text = raw_curve;
        bad_text.replace(at, from.size(), to);
        const auto bad_path = dir / (std::string("curve_bad_") + label + ".toml");
        write_file(bad_path, bad_text);
        check(!cfc::load_curves(bad_path.string()).has_value(), what);
    };
    rejects_curve_replacement("a huge curve temperature is rejected before narrowing",
                              "points = [[35, 10]", "points = [[9223372036854775807, 10]",
                              "point_temp_huge");
    rejects_curve_replacement("a huge curve speed is rejected before narrowing",
                              "points = [[35, 10]", "points = [[35, 9223372036854775807]",
                              "point_speed_huge");
    rejects_curve_replacement("a huge safety_temp is rejected before narrowing",
                              "safety_temp = 95", "safety_temp = 9223372036854775807",
                              "safety_huge");
    rejects_curve_replacement("a huge curve interval is rejected before narrowing",
                              "interval = 3", "interval = 9223372036854775807", "interval_huge");
    rejects_curve_replacement("a huge curve transition is rejected before narrowing",
                              "transition = 4", "transition = 9223372036854775807",
                              "transition_huge");
    rejects_curve_replacement("a huge curve slew rate is rejected before narrowing",
                              "up_rate = 80", "up_rate = 9223372036854775807", "up_rate_huge");
    rejects_curve_replacement("a huge curve tick is rejected before narrowing",
                              "tick_ms = 150", "tick_ms = 9223372036854775807", "tick_huge");
    rejects_curve_replacement("an out-of-range Fan Assist level is rejected before narrowing",
                              "cpu_to_gpu_level3 = 12", "cpu_to_gpu_level3 = 9223372036854775807",
                              "assist_level_huge");
    rejects_curve_replacement("invalid Fan Assist level ordering is rejected",
                              "cpu_to_gpu_level2 = 10", "cpu_to_gpu_level2 = 3",
                              "assist_level_order");
    rejects_curve_replacement("an out-of-range Force Cooling threshold is rejected",
                              "target_temp = 92", "target_temp = 9223372036854775807",
                              "force_temp_huge");

    const auto bad = dir / L"curve_bad.toml";
    std::ofstream f(bad, std::ios::binary | std::ios::trunc);
    f << "enabled = true\n[cpu]\nsafety_temp = 90\npoints = [[60, 40], [40, 20]]\n"
         "[gpu]\nsafety_temp = 90\npoints = [[40, 20], [60, 40]]\n";
    f.close();
    check(!cfc::load_curves(bad.string()).has_value(), "descending curve temperatures rejected");

    const auto missing = dir / L"curve_created.toml";
    std::error_code ec;
    std::filesystem::remove(missing, ec);
    auto created = cfc::load_curves(missing.string());
    check(created.has_value() && std::filesystem::exists(missing),
          "missing curve file is created from defaults");

    const auto over_limit = dir / L"curve_too_many.toml";
    cfc::Curves dense = defaults;
    dense.cpu.points.clear();
    for (int i = 0; i <= 32; ++i)
        dense.cpu.points.emplace_back(i * 2, i * 3);
    check(!cfc::save_curves(over_limit.string(), dense),
          "a curve with more than 32 points is rejected");
    dense.cpu.points.pop_back();
    check(cfc::save_curves(over_limit.string(), dense),
          "a curve with exactly 32 points is accepted");

    // speed_at_f() is called hundreds of times while painting. The cache must be
    // reused for repeated queries and invalidated when a control point changes.
    const double before = defaults.cpu.speed_at_f(57.5);
    cfc::FanCurve edited = defaults.cpu;
    check(edited.speed_at_f(57.5) == before, "copied curve keeps the same interpolation");
    edited.points[4].second = 80; // the control point at 60 C, next to 57.5 C
    const double after = edited.speed_at_f(57.5);
    check(after > before + 0.5, "editing a point invalidates the interpolation cache");
    edited.points[4].second = defaults.cpu.points[4].second;
    check(edited.speed_at_f(57.5) == before, "restoring a point restores the interpolation");
}

cfc::FanPolicyInput healthy_policy_input() {
    cfc::FanPolicyInput in;
    in.curve_mode = true;
    in.cpu_state = cfc::TempReadState::Fresh;
    in.gpu_state = cfc::TempReadState::Fresh;
    in.cpu_temp = 90;
    in.gpu_temp = 50;
    in.cpu_base_target = 100;
    in.gpu_base_target = 40;
    return in;
}

void test_fan_policy() {
    constexpr std::uint64_t ms = 1'000'000;
    cfc::FanAssistConfig assist;
    assist.enabled = true;
    cfc::ForceCoolingConfig force;
    cfc::FanPolicy policy;
    auto in = healthy_policy_input();

    auto out = policy.evaluate(assist, force, in, 1000 * ms);
    check(!out.assist_active[1] && out.assist_add[1] == 0,
          "Fan Assist does not trigger before its delay");
    out = policy.evaluate(assist, force, in, 2999 * ms);
    check(!out.assist_active[1], "Fan Assist still waits just before 2 s");
    out = policy.evaluate(assist, force, in, 3000 * ms);
    check(out.assist_active[1] && out.assist_add[1] == 15 &&
              !out.assist_active[0] && out.assist_add[0] == 0,
          "CPU->GPU Fan Assist activates at 2 s and adds the 100% tier");

    in.cpu_base_target = 88;
    in.cpu_temp = 84;
    out = policy.evaluate(assist, force, in, 4000 * ms);
    check(out.assist_active[1] && out.assist_add[1] == 5,
          "active assist stays latched by hysteresis and drops to the 90% tier");

    in.cpu_base_target = 85;
    out = policy.evaluate(assist, force, in, 5000 * ms);
    check(out.assist_active[1], "assist remains active during the release delay");
    out = policy.evaluate(assist, force, in, 9999 * ms);
    check(out.assist_active[1], "assist waits the full 5 s release delay");
    out = policy.evaluate(assist, force, in, 10000 * ms);
    check(!out.assist_active[1] && out.assist_add[1] == 0,
          "assist releases after 5 s below the hysteresis band");

    // A stale auxiliary sensor is not low temperature: it must not start assist.
    cfc::FanPolicy fresh_policy;
    in = healthy_policy_input();
    in.gpu_state = cfc::TempReadState::Stale;
    out = fresh_policy.evaluate(assist, force, in, 0);
    out = fresh_policy.evaluate(assist, force, in, 50000 * ms);
    check(!out.assist_active[1], "stale auxiliary temperature cannot trigger Fan Assist");
    in.curve_mode = false;
    in.gpu_state = cfc::TempReadState::Fresh;
    out = fresh_policy.evaluate(assist, force, in, 60000 * ms);
    check(!out.assist_active[1], "Fan Assist is inert when curve mode is disabled");

    // The opposite direction uses its own independent level settings.
    cfc::FanPolicy reverse_policy;
    cfc::FanAssistConfig reverse;
    reverse.enabled = true;
    reverse.cpu_to_gpu = false;
    reverse.gpu_to_cpu_level3 = 11;
    in = healthy_policy_input();
    in.cpu_temp = 60;
    in.gpu_temp = 90;
    in.cpu_base_target = 40;
    in.gpu_base_target = 100;
    out = reverse_policy.evaluate(reverse, force, in, 0);
    check(out.assist_add[0] == 0, "reverse assist has a trigger delay too");
    out = reverse_policy.evaluate(reverse, force, in, 2000 * ms);
    check(out.assist_active[0] && out.assist_add[0] == 11 && out.assist_add[1] == 0,
          "GPU->CPU assist uses its independent PWM level");
    auto stale_primary = in;
    stale_primary.gpu_state = cfc::TempReadState::Stale;
    out = reverse_policy.evaluate(reverse, force, stale_primary, 3100 * ms);
    check(out.assist_active[0],
          "a stale primary GPU reading does not instantly drop an active assist");

    // Force Cooling: manual ON performs one temperature check. It only becomes
    // full-speed when at least one source is at/above target; if both are
    // already below target, the manual request cancels itself.
    force.target_temp = 60;
    force.enabled = false;
    cfc::FanPolicy manual_policy;
    in = healthy_policy_input();
    in.cpu_temp = 95;
    in.gpu_temp = 95;
    out = manual_policy.evaluate(assist, force, in, 20000 * ms);
    check(!out.force_cooling,
          "hot CPU/GPU temperatures never auto-start Force Cooling while it is off");
    out = manual_policy.evaluate(assist, force, in, 20001 * ms);
    check(!out.force_cooling, "Force Cooling stays off until manually enabled");

    force.enabled = true;
    in = healthy_policy_input();
    in.cpu_temp = 59;
    in.gpu_temp = 59;
    out = manual_policy.evaluate(assist, force, in, 0);
    check(!out.force_cooling && out.force_cooling_finished,
          "manual ON below the target cancels instead of ramping the fans up");
    in.cpu_temp = 80;
    out = manual_policy.evaluate(assist, force, in, ms);
    check(!out.force_cooling && out.force_cooling_finished,
          "a cancelled manual request does not restart when temperature rises later");

    // A new manual ON at exactly target starts full speed; dropping both below
    // target finishes it, and it must not re-arm while still marked completed.
    force.enabled = false;
    out = manual_policy.evaluate(assist, force, in, 2 * ms);
    force.enabled = true;
    in = healthy_policy_input();
    in.cpu_temp = 60;
    in.gpu_temp = 59;
    out = manual_policy.evaluate(assist, force, in, 3 * ms);
    check(out.force_cooling && !out.force_cooling_finished,
          "manual ON with CPU exactly at 60 C starts Force Cooling");
    in.cpu_temp = 59;
    out = manual_policy.evaluate(assist, force, in, 4 * ms);
    check(!out.force_cooling && out.force_cooling_finished,
          "both sources below target auto-cancel an active Force Cooling run");
    in.cpu_temp = 80;
    out = manual_policy.evaluate(assist, force, in, 5 * ms);
    check(!out.force_cooling && out.force_cooling_finished,
          "finished Force Cooling does not auto-restart from heat");
    force.enabled = false;
    out = manual_policy.evaluate(assist, force, in, 6 * ms);
    check(!out.force_cooling && !out.force_cooling_finished,
          "switching off clears the finished latch for the next manual request");

    // The GPU alone can pass the 60 C check; both sources must be below target
    // before the active override ends.
    cfc::FanPolicy gpu_policy;
    force.enabled = true;
    in = healthy_policy_input();
    in.cpu_temp = 59;
    in.gpu_temp = 60;
    out = gpu_policy.evaluate(assist, force, in, 0);
    check(out.force_cooling, "manual ON with GPU exactly at 60 C starts Force Cooling");
    in.gpu_temp = 60;
    out = gpu_policy.evaluate(assist, force, in, ms);
    check(out.force_cooling, "GPU exactly at target is not below target");
    in.gpu_temp = 62;
    out = gpu_policy.evaluate(assist, force, in, 2 * ms);
    check(out.force_cooling, "a hot GPU keeps the active override on");
    in.gpu_temp = 59;
    out = gpu_policy.evaluate(assist, force, in, 3 * ms);
    check(!out.force_cooling && out.force_cooling_finished,
          "GPU below target finishes only when the CPU is also below target");

    // CPU-only machines ignore the absent GPU for the initial check and finish.
    cfc::FanPolicy cpu_policy;
    force.enabled = true;
    in = healthy_policy_input();
    in.gpu_state = cfc::TempReadState::Absent;
    in.cpu_temp = 60;
    out = cpu_policy.evaluate(assist, force, in, 0);
    check(out.force_cooling, "CPU-only machine starts at the 60 C target");
    in.cpu_temp = 59;
    out = cpu_policy.evaluate(assist, force, in, ms);
    check(!out.force_cooling && out.force_cooling_finished,
          "CPU-only machine cancels once its CPU is below target");

    // Missing readings are neither hot nor cold. Pending ON waits; active runs
    // and below-target checks are blocked by a stale expected sensor.
    cfc::FanPolicy stale_policy;
    force.enabled = true;
    in = healthy_policy_input();
    in.gpu_state = cfc::TempReadState::Absent;
    in.cpu_state = cfc::TempReadState::Stale;
    in.cpu_temp = 50;
    out = stale_policy.evaluate(assist, force, in, 0);
    check(!out.force_cooling && !out.force_cooling_finished,
          "manual ON with a stale CPU stays pending rather than starting or cancelling");
    in.cpu_state = cfc::TempReadState::Fresh;
    in.cpu_temp = 59;
    out = stale_policy.evaluate(assist, force, in, ms);
    check(!out.force_cooling && out.force_cooling_finished,
          "fresh below-target CPU then cancels the pending manual request");
    force.enabled = false;
    out = stale_policy.evaluate(assist, force, in, 2 * ms);
    force.enabled = true;
    in.cpu_temp = 70;
    out = stale_policy.evaluate(assist, force, in, 3 * ms);
    check(out.force_cooling, "fresh CPU above 60 C arms the next sample");
    in.cpu_state = cfc::TempReadState::Stale;
    in.cpu_temp = 40;
    out = stale_policy.evaluate(assist, force, in, 4 * ms);
    check(out.force_cooling && !out.force_cooling_finished,
          "a stale CPU reading never auto-finishes active Force Cooling");
    in.cpu_state = cfc::TempReadState::Fresh;
    in.cpu_temp = 59;
    in.gpu_state = cfc::TempReadState::Stale;
    in.gpu_temp = 40;
    out = stale_policy.evaluate(assist, force, in, 5 * ms);
    check(out.force_cooling && !out.force_cooling_finished,
          "a stale monitored GPU blocks Force Cooling auto-finish");
    in.gpu_state = cfc::TempReadState::IdleKnown;
    out = stale_policy.evaluate(assist, force, in, 6 * ms);
    check(out.force_cooling && !out.force_cooling_finished,
          "an idle-paused cached GPU reading is not fresh enough to finish Force Cooling");
    in.gpu_state = cfc::TempReadState::Fresh;
    out = stale_policy.evaluate(assist, force, in, 7 * ms);
    check(!out.force_cooling && out.force_cooling_finished,
          "a fresh below-target GPU reading permits Force Cooling auto-finish");
}

void test_dts() {
    // The classic "100 - 21 = 79" case from the field: a 21 C margin on a
    // 100 C TjMax must read 79 C, not 21 C.
    check(cfc::dts_margin_to_c(21, 100) == 79, "DTS margin converts to 79 C at 21/100");
    check(cfc::dts_margin_to_c(0, 100) == 100, "margin 0 means at TjMax");
    check(cfc::dts_margin_to_c(30, 105) == 75, "TjMax 105 with margin 30");
    check(cfc::dts_margin_to_c(127, 100) == 0, "negative result clamps to 0");
}

} // namespace

int main() {
    const auto dir = std::filesystem::temp_directory_path() / "cfc_tests";
    std::error_code ec;
    std::filesystem::create_directories(dir, ec);
    cfc::init_log((dir / "cfc_test.log").string());

    test_law();
    test_configuration_boundaries();
    test_config(dir);
    test_curves(dir);
    test_fan_policy();
    test_dts();

    std::printf("\n%s (%d failure%s)\n", g_failures == 0 ? "PASS" : "FAIL", g_failures,
                g_failures == 1 ? "" : "s");
    return g_failures == 0 ? 0 : 1;
}
