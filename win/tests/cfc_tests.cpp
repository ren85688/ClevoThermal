// Unit tests for the pieces that do not need a driver: the speed law and the
// configuration parser. Built and run by win\build-tests.ps1.
#include "config.hpp"
#include "control_law.hpp"
#include "curve.hpp"
#include "dts.hpp"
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
}

void test_curves(const std::filesystem::path& dir) {
    const cfc::Curves defaults = cfc::default_curves();
    check(defaults.enabled, "default curve is enabled");
    check(defaults.up_rate == 10 && defaults.down_rate == 10, "default slew rates");
    check(defaults.rate_limit, "rate limiting is on by default");
    check(defaults.tick_ms == 200, "default curve tick");
    check(defaults.transition_c == 3, "default transition temperature");
    check(!defaults.show_rpm && !defaults.show_power, "detail rows default to hidden");
    check(defaults.cpu.speed_at(30) == 0, "curve floor below the first point");
    check(defaults.cpu.speed_at(45) == 15, "curve on the first table point");
    check(defaults.cpu.speed_at(50) == 20, "curve on a table point");
    check(defaults.cpu.speed_at(55) == 26, "curve on another table point");
    check(defaults.cpu.speed_at(200) == 100, "curve above the last point uses its speed");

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
    test_config(dir);
    test_curves(dir);
    test_dts();

    std::printf("\n%s (%d failure%s)\n", g_failures == 0 ? "PASS" : "FAIL", g_failures,
                g_failures == 1 ? "" : "s");
    return g_failures == 0 ? 0 : 1;
}
