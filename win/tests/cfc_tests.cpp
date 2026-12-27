// Unit tests for the pieces that do not need a driver: the speed law and the
// configuration parser. Built and run by win\build-tests.ps1.
#include "config.hpp"
#include "config_util.hpp"
#include "control_law.hpp"
#include "curve.hpp"
#include "disk_cache.hpp"
#include "dts.hpp"
#include "fan_policy.hpp"
#include "gpu_text.hpp"
#include "log.hpp"
#include "platform.hpp"
#include "power_backup.hpp"

#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <new>
#include <string>
#include <thread>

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
    PowerHistory hist;
    for (int i = 0; i < 10; i++)
        hist.push(i);
    check(hist.size() == cfc::kMaxPowerSamples,
          "ring history tracks up to its fixed five-sample display window");
    check(std::fabs(hist.average_tail(5) - 7.0) < 1e-9, "average of the newest samples");
    check(std::fabs(hist.average_tail(2) - 8.5) < 1e-9, "average of a shorter tail");
    hist.clear();
    check(hist.size() == 0 && hist.average_tail(3) == 0.0,
          "cleared ring history averages to zero");
    for (int i = 0; i < static_cast<int>(cfc::kMaxPowerSamples) + 10; ++i)
        hist.push(i);
    check(hist.size() == cfc::kMaxPowerSamples, "ring history is capped at its fixed capacity");
    check(std::fabs(hist.average_tail(cfc::kMaxPowerSamples) - 12.0) < 1e-9,
          "wrapped history averages the newest full window");
    check(std::fabs(hist.average_tail(5) - 12.0) < 1e-9,
          "wrapped history keeps newest samples in order");

    // Curve-mode slew limiting: 60 %/s up, 20 %/s down. Fractional percent is
    // carried between ticks so low rates are exact at a 200 ms tick.
    cfc::SlewState slew;
    check(slew_step(20, 89, 60, 20, 1.0, slew) == 80, "up rate 60 %/s over 1 s");
    slew.reset();
    check(slew_step(20, 89, 60, 20, 2.0, slew) == 89, "2 s reaches the target");
    slew.reset();
    check(slew_step(89, 40, 60, 20, 1.0, slew) == 69, "down rate 20 %/s over 1 s");
    slew.reset();
    check(slew_step(89, 40, 60, 20, 0.1, slew) == 87, "100 ms tick at 20 %/s moves 2% down");
    slew.reset();
    check(slew_step(50, 50, 60, 20, 1.0, slew) == 50, "steady state does not move");

    // Low rate: 1 %/s at a 200 ms tick must move 1% every fifth tick, not 1%
    // per tick (the old integer rounding turned 1 %/s into 5 %/s).
    slew.reset();
    check(slew_step(40, 90, 1, 1, 0.2, slew) == 40,
          "1 %/s after 200 ms has not yet reached a whole percent");
    check(slew_step(40, 90, 1, 1, 0.2, slew) == 40, "second 200 ms tick still below 1%");
    check(slew_step(40, 90, 1, 1, 0.2, slew) == 40, "third 200 ms tick still below 1%");
    check(slew_step(40, 90, 1, 1, 0.2, slew) == 40, "fourth 200 ms tick accrues 0.8%");
    check(slew_step(40, 90, 1, 1, 0.2, slew) == 41,
          "fifth 200 ms tick emits exactly 1% at 1 %/s");

    // A rejected/skipped write refunds the deducted step so no movement is lost.
    slew.reset();
    check(slew_step(40, 90, 10, 10, 0.5, slew) == 45, "10 %/s over 0.5 s moves 5%");
    slew.refund();
    check(std::fabs(slew.carry - 5.0) < 1e-9,
          "refund restores the unapplied step to the fractional carry");
    check(slew_step(40, 90, 10, 10, 0.5, slew) == 50,
          "a refunded step is retried together with the next tick's allowance");
    slew.commit();
    check(slew.carry == 0.0 && slew.pending_step == 0, "commit leaves no pending step");

    // Direction reversal drops carry accumulated in the opposite direction.
    slew.reset();
    check(slew_step(40, 90, 1, 10, 0.2, slew) == 40, "1 %/s up accrues without moving");
    check(slew_step(40, 30, 1, 10, 0.2, slew) == 38,
          "reversal discards upward carry and moves down at the down rate");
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
    policy.reset();
    check(policy.due(4002, false), "reset makes the next enumeration due immediately");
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
        check(cfg->cpu.max_speed == 100 && cfg->gpu.max_speed == 100 &&
                  cfg->gpu_cpu_only.max_speed == 100,
              "default fan speed ceilings are 100%");
        check(cfg->cpu_temp_source == "auto", "default cpu_temp_source");
        check(cfg->gpu_detect.proc_exclude.size() == 2, "default gpu_proc_exclude");
    }

    const auto legacy_keys = dir / L"legacy_keys.toml";
    write_file(legacy_keys,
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
    auto legacy_cfg = cfc::load_config(legacy_keys.string());
    check(legacy_cfg && legacy_cfg->cpu.max_speed == 100 && legacy_cfg->gpu.max_speed == 100 &&
              legacy_cfg->gpu_cpu_only.max_speed == 100,
          "legacy temperature/power tuning keys are ignored and old configs still load");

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
    const std::string source_key = "cpu_temp_source=\"auto\"";
    const auto pos = text.find(source_key);
    if (pos != std::string::npos)
        text.replace(pos, source_key.size(), "cpu_temp_source=\"core\"");
    write_file(core_source, text);
    auto parsed = cfc::load_config(core_source.string());
    check(parsed.has_value() && parsed->cpu_temp_source == "core",
          "cpu_temp_source is read from config.toml");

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
    rejects_replacement("a huge max_speed is rejected before narrowing", "max_speed=100",
                        "max_speed=9223372036854775807", "max_speed_huge");
    rejects_replacement("a negative max_speed is rejected", "max_speed=100", "max_speed=-1",
                        "max_speed_negative");
    rejects_replacement("a huge gpu_sleep_delay is rejected before millisecond multiplication",
                        "gpu_sleep_delay=30", "gpu_sleep_delay=9223372036854775807",
                        "gpu_delay_huge");
    rejects_replacement("a huge gpu_sleep_temp is rejected before narrowing",
                        "gpu_sleep_temp=60", "gpu_sleep_temp=9223372036854775807",
                        "gpu_temp_huge");
}

void test_config_updates(const std::filesystem::path& dir) {
    const auto path = dir / L"update_keys.toml";
    std::error_code ec;
    std::filesystem::remove(path, ec);
    check(cfc::load_config(path.string()).has_value(), "config for update test is created");

    std::string text;
    {
        std::ifstream in(path, std::ios::binary);
        text.assign(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
    }
    const auto add_spaces = [&text](const std::string& from, const std::string& to) {
        const auto at = text.find(from);
        if (at != std::string::npos)
            text.replace(at, from.size(), to);
    };
    add_spaces("ec_backend=\"auto\"", "ec_backend = \"auto\"");
    add_spaces("temp_source=\"auto\"", "temp_source = \"auto\"");
    write_file(path, text);
    check(cfc::load_config(path.string()).has_value(),
          "a hand-edited config with spaces around = still loads");

    const bool updated = cfc::update_config_keys(path.string(), {{"ec_backend", "wmi"}});
    auto reloaded = cfc::load_config(path.string());
    check(updated && reloaded && reloaded->ec_backend == "wmi" && reloaded->temp_source == "auto",
          "update_config_keys replaces a spaced key in place without adding a duplicate");

    // A duplicate key from an older build must be collapsed into one entry.
    const std::string dup_line = "temp_source=\"auto\"";
    const auto at = text.find("\n" + dup_line);
    if (at != std::string::npos)
        text.insert(at + 1, "temp_source = \"wmi\"\r\n");
    write_file(path, text);
    const bool collapsed = cfc::update_config_keys(path.string(), {{"temp_source", "pawnio"}});
    auto after = cfc::load_config(path.string());
    check(collapsed && after && after->temp_source == "pawnio",
          "update_config_keys leaves a single valid key when the file had duplicates");

    // C-01: section headers and value lines with trailing comments. A comment
    // after an unquoted # is user documentation and must survive in-place
    // updates; the section header must still be recognised as [general].
    const auto comments_path = dir / L"update_comments.toml";
    write_file(comments_path,
               "[general] # section note\n"
               "ec_backend = \"wmi\" # user note\n"
               "temp_source = \"auto\"\n");
    check(cfc::update_config_keys(comments_path.string(), {{"ec_backend", "pawnio"}}),
          "update_config_keys updates a key next to a commented section header");
    std::string commented;
    {
        std::ifstream in(comments_path, std::ios::binary);
        commented.assign(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
    }
    check(commented.find("[general] # section note") != std::string::npos &&
              commented.find("ec_backend=\"pawnio\"  # user note") != std::string::npos &&
              commented.find("temp_source = \"auto\"") != std::string::npos,
          "in-place config updates keep section and value-line trailing comments");
}

void test_curves(const std::filesystem::path& dir) {
    const cfc::Curves defaults = cfc::default_curves();
    check(defaults.up_rate == 10 && defaults.down_rate == 10, "default slew rates");
    check(defaults.rate_limit, "rate limiting is on by default");
    check(defaults.tick_ms == 200, "default curve tick");
    check(defaults.transition_c == 3, "default transition temperature");
    check(defaults.up_confirm_sec == 6, "default upward confirmation window");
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
    custom.interval_sec = 3;
    custom.transition_c = 4;
    custom.up_confirm_sec = 9;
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
        check(loaded->interval_sec == 3, "interval round-trips");
        check(loaded->transition_c == 4, "transition round-trips");
        check(loaded->up_confirm_sec == 9, "upward confirmation window round-trips");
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

    // A curve.toml written before up_confirm_sec existed gets the new default
    // (6 s) instead of silently disabling transient-spike suppression.
    std::string raw_without_confirm;
    {
        std::ifstream in(path, std::ios::binary);
        raw_without_confirm.assign(std::istreambuf_iterator<char>(in),
                                   std::istreambuf_iterator<char>());
    }
    {
        const auto p = raw_without_confirm.find("up_confirm_sec");
        check(p != std::string::npos, "saved curve includes up_confirm_sec");
        if (p != std::string::npos) {
            const auto line_start = raw_without_confirm.rfind('\n', p);
            const auto line_end = raw_without_confirm.find('\n', p);
            raw_without_confirm.erase(line_start == std::string::npos ? 0 : line_start + 1,
                                      (line_end == std::string::npos
                                           ? raw_without_confirm.size()
                                           : line_end + 1) -
                                          (line_start == std::string::npos ? 0 : line_start + 1));
        }
    }
    const auto no_confirm = dir / L"curve_no_confirm.toml";
    write_file(no_confirm, raw_without_confirm);
    auto no_confirm_loaded = cfc::load_curves(no_confirm.string());
    check(no_confirm_loaded && no_confirm_loaded->up_confirm_sec == 6,
          "old curve.toml without up_confirm_sec defaults to 6 s confirmation");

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
    const auto disabled_legacy = dir / L"curve_disabled_legacy.toml";
    const std::string original_legacy = "enabled = false\n" + raw_curve;
    write_file(disabled_legacy, original_legacy);
    {
        std::error_code backup_cleanup_ec;
        for (int i = 0; i <= 100; ++i) {
            const std::string suffix = i == 0 ? "" : "." + std::to_string(i);
            std::filesystem::remove_all(disabled_legacy.string() + ".pre-v2.17.bak" + suffix,
                                        backup_cleanup_ec);
        }
    }
    auto migrated = cfc::load_curves(disabled_legacy.string());
    std::string migrated_text;
    std::string backup_text;
    {
        std::ifstream in(disabled_legacy, std::ios::binary);
        migrated_text.assign(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
        std::ifstream bak(disabled_legacy.string() + ".pre-v2.17.bak", std::ios::binary);
        backup_text.assign(std::istreambuf_iterator<char>(bak), std::istreambuf_iterator<char>());
    }
    check(migrated && migrated->cpu.points.size() == 3 &&
              migrated->fan_assist.enabled && migrated->force_cooling.target_temp == 92,
          "legacy enabled=false curve migrates to curve-only control with settings intact");
    check(backup_text == original_legacy &&
              migrated_text.find("enabled = false") == std::string::npos,
          "legacy disabled curve keeps an exact backup and is rewritten without the mode flag");

    const auto backup_blocked = dir / L"curve_backup_blocked.toml";
    write_file(backup_blocked, original_legacy);
    const std::string backup_base = backup_blocked.string() + ".pre-v2.17.bak";
    std::error_code dir_ec;
    for (int i = 0; i <= 100; ++i) {
        const std::string suffix = i == 0 ? "" : "." + std::to_string(i);
        std::filesystem::remove_all(backup_base + suffix, dir_ec);
    }
    std::filesystem::create_directories(backup_base, dir_ec);
    for (int i = 1; i <= 100; ++i)
        std::filesystem::create_directories(backup_base + "." + std::to_string(i), dir_ec);
    auto blocked_migration = cfc::load_curves(backup_blocked.string());
    std::string untouched;
    {
        std::ifstream in(backup_blocked, std::ios::binary);
        untouched.assign(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
    }
    check(blocked_migration && untouched == original_legacy,
          "failed backup leaves the legacy curve file untouched");
    for (int i = 0; i <= 100; ++i) {
        const std::string suffix = i == 0 ? "" : "." + std::to_string(i);
        std::filesystem::remove_all(backup_base + suffix, dir_ec);
    }

    const auto atomic_path = dir / L"curve_atomic.toml";
    check(cfc::save_curves(atomic_path.string(), custom),
          "atomic writer creates the curve file");
    std::string original_atomic;
    {
        std::ifstream in(atomic_path, std::ios::binary);
        original_atomic.assign(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
    }
    std::filesystem::remove_all(atomic_path.string() + ".tmp", dir_ec);
    std::filesystem::create_directory(atomic_path.string() + ".tmp", dir_ec);
    check(!cfc::save_curves(atomic_path.string(), defaults),
          "atomic writer reports failure when its temporary file cannot be created");
    std::string after_failed_save;
    {
        std::ifstream in(atomic_path, std::ios::binary);
        after_failed_save.assign(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
    }
    check(after_failed_save == original_atomic,
          "failed save preserves the previous curve file byte-for-byte");
    std::filesystem::remove_all(atomic_path.string() + ".tmp", dir_ec);
    check(cfc::save_curves(atomic_path.string(), defaults) &&
              !std::filesystem::exists(atomic_path.string() + ".tmp"),
          "successful atomic save replaces the file and removes the temporary file");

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

    // Curve editor capacity: the table's 10 fixed temperatures become curve
    // nodes on save, so adding graph points must reserve slots for missing rows.
    {
        cfc::FanCurve reserve;
        // 22 non-table points + 8 table temps (missing 45 and 90) => synced 32.
        for (int t = 0; t < 22; ++t)
            reserve.points.emplace_back(t, 20);
        for (int t : {85, 80, 75, 70, 65, 60, 55, 50}) {
            check(cfc::set_curve_point_checked(reserve, t, 40), "table sync: adding table temp fits");
        }
        check(cfc::synced_curve_point_count(reserve) == 32 &&
                  cfc::missing_curve_table_points(reserve) == 2,
              "table sync: synced count reserves the two missing table temperatures");
        check(!cfc::set_curve_point_checked(reserve, 100, 60) &&
                  reserve.points.size() == 30,
              "table sync: new graph point is rejected because the table reserve fills 32");
        check(cfc::set_curve_point_checked(reserve, 45, 70) &&
                  cfc::missing_curve_table_points(reserve) == 1 &&
                  cfc::synced_curve_point_count(reserve) == 32,
              "table sync: editing a missing table temperature inserts it at exactly 32");
        check(!cfc::set_curve_point_checked(reserve, 102, 60) &&
                  reserve.points.size() == 31,
              "table sync: after a table point is inserted, new graph points stay blocked at 32");
        check(cfc::set_curve_point_checked(reserve, 0, 55) && reserve.points.size() == 31 &&
                  reserve.points.front().second == 55,
              "table sync: updating an existing point is always allowed at the limit");
        check(cfc::synced_curve_point_count(reserve) == 32,
              "table sync: existing-point updates do not change synced size");

        // Exactly at the limit with every table temperature already present.
        cfc::FanCurve full = cfc::default_curves().cpu; // 12 points incl. all 10 table temps
        int next_temp = 0;
        while (full.points.size() < 32) {
            bool used = false;
            for (const auto& [t, s] : full.points) {
                (void)s;
                if (t == next_temp) {
                    used = true;
                    break;
                }
            }
            if (!used && cfc::set_curve_point_checked(full, next_temp, 30))
                check(full.points.size() <= 32, "table sync: point count never exceeds 32");
            ++next_temp;
        }
        check(full.points.size() == 32 && cfc::missing_curve_table_points(full) == 0 &&
                  cfc::synced_curve_point_count(full) == 32,
              "table sync: 32-point curve containing all table temps is at capacity");
        check(!cfc::set_curve_point_checked(full, 119, 50) && full.points.size() == 32,
              "table sync: 33rd point is rejected on a full curve");
        check(cfc::set_curve_point_checked(full, 119, 100) == false &&
                  cfc::set_curve_point_checked(full, 0, 33) && full.points.size() == 32,
              "table sync: 32-point curve still accepts updates to existing points");

        // A legacy/hand-written 32-point curve missing table temps: save needs
        // 42 points after syncing, so the editor must report the real reason and
        // both table insertion and graph insertion are refused.
        cfc::FanCurve dense_missing;
        for (int t = 0; t < 32; ++t)
            dense_missing.points.emplace_back(t, 10);
        check(cfc::missing_curve_table_points(dense_missing) == 10 &&
                  cfc::synced_curve_point_count(dense_missing) == 42,
              "table sync: 32 points missing all table temps sync to 42 points");
        check(!cfc::set_curve_point_checked(dense_missing, 45, 50) &&
                  dense_missing.points.size() == 32,
              "table sync: inserting a table temperature into an over-capacity curve is refused");
        check(!cfc::set_curve_point_checked(dense_missing, 100, 50),
              "table sync: graph insertion into an over-capacity curve is refused");
        check(cfc::set_curve_point_checked(dense_missing, 0, 42) && dense_missing.points.size() == 32,
              "table sync: existing point updates still work on an over-capacity curve");
    }

    // speed_at_f() is called hundreds of times while painting. The cache must be
    // reused for repeated queries and invalidated when a control point changes.
    const double before = defaults.cpu.speed_at_f(57.5);
    cfc::FanCurve edited = defaults.cpu;
    check(edited.speed_at_f(57.5) == before, "copied curve keeps the same interpolation");
    edited.points[4].second = 80; // the control point at 60 C, next to 57.5 C
    const double after = edited.speed_at_f(57.5);
    check(after > before + 0.5, "editing a point invalidates the interpolation cache");
    check(curve_queries_do_not_allocate(edited) == false,
          "a stale cache uses a pure local fallback without mutating shared state");
    edited.rebuild_cache();
    check(curve_queries_do_not_allocate(edited),
          "explicit cache rebuild restores allocation-free read-only queries");
    edited.points[4].second = defaults.cpu.points[4].second;
    check(edited.speed_at_f(57.5) == before, "restoring a point restores the interpolation");
    edited.rebuild_cache();
    std::atomic<bool> readers_ok{true};
    {
        std::vector<std::jthread> readers;
        for (int i = 0; i < 4; ++i)
            readers.emplace_back([&] {
                for (int n = 0; n < 2000; ++n) {
                    if (edited.speed_at(57) != defaults.cpu.speed_at(57) ||
                        edited.speed_at_f(57.5) != before)
                        readers_ok = false;
                }
            });
    }
    check(readers_ok, "prepared curve cache supports concurrent read-only interpolation");
}

cfc::FanPolicyInput healthy_policy_input() {
    cfc::FanPolicyInput in;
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

void test_fan_policy_release_clamp() {
    // S-03: temp_trigger - hysteresis must clamp at 0. With a low trigger and
    // large hysteresis, a primary temperature of 0 C must no longer satisfy
    // `temp > negative_threshold` forever.
    constexpr std::uint64_t ms = 1'000'000;
    cfc::FanAssistConfig assist;
    assist.enabled = true;
    assist.cpu_temp_trigger = 2;
    assist.cpu_duty_trigger = 90;
    assist.release_hysteresis = 5;
    assist.trigger_delay_ms = 0;
    assist.release_delay_ms = 1000;
    assist.gpu_assist_max_temp = 70;
    cfc::ForceCoolingConfig force;
    cfc::FanPolicy policy;
    auto in = healthy_policy_input();
    in.cpu_state = cfc::TempReadState::Fresh;
    in.gpu_state = cfc::TempReadState::Fresh;
    in.cpu_temp = 2;
    in.cpu_base_target = 90;
    in.gpu_temp = 40;
    auto out = policy.evaluate(assist, force, in, 0);
    check(out.assist_active[1], "low-trigger Fan Assist activates immediately");
    // Keep the primary duty high so only the clamped temperature leg decides;
    // 0 C must count as below the release threshold and release after the delay.
    in.cpu_temp = 0;
    in.cpu_base_target = 95;
    policy.evaluate(assist, force, in, ms);
    out = policy.evaluate(assist, force, in, 2000 * ms);
    check(!out.assist_active[1],
          "temperature release threshold clamps at 0 C so 0 C cannot hold assist forever");
}

void test_dts() {
    // The classic "100 - 21 = 79" case from the field: a 21 C margin on a
    // 100 C TjMax must read 79 C, not 21 C.
    check(cfc::dts_margin_to_c(21, 100) == 79, "DTS margin converts to 79 C at 21/100");
    check(cfc::dts_margin_to_c(0, 100) == 100, "margin 0 means at TjMax");
    check(cfc::dts_margin_to_c(30, 105) == 75, "TjMax 105 with margin 30");
    check(cfc::dts_margin_to_c(127, 100) == 0, "negative result clamps to 0");
}

void test_gpu_text() {
    using namespace cfc;
    GpuMeter m;
    check(parse_smi_meter_text("55, 42.50, 17\n", &m) && m.temp_c == 55 &&
              std::fabs(m.power_w - 42.5) < 1e-9 && m.util_pct == 17 && m.util_valid,
          "nvidia-smi row parses temperature, power and utilization");
    check(parse_smi_meter_text("60, [N/A], [N/A]\r\n", &m) && m.temp_c == 60 && m.power_w == 0.0 &&
              m.util_pct == 0 && !m.util_valid,
          "unknown power/utilization keep the temperature and mark utilization invalid");
    check(parse_smi_meter_text("55, 10.0, 20\n70, 20.0, 30\n", &m) && m.temp_c == 55 &&
              m.util_pct == 20,
          "only the first GPU row is used");
    check(!parse_smi_meter_text("[N/A], 10.0, 5\n", &m),
          "an N/A temperature rejects the whole row");
    check(!parse_smi_meter_text("55.0, 10.0, 5\n", &m),
          "a non-integer temperature is rejected");
    check(!parse_smi_meter_text("200, 10.0, 5\n", &m),
          "an out-of-range temperature is rejected");
    check(!parse_smi_meter_text("55C, 10.0, 5\n", &m),
          "trailing characters in the temperature field are rejected");
    check(parse_smi_meter_text("55, 10.0W, 5\n", &m) && m.power_w == 0.0 && m.util_pct == 5 &&
              m.util_valid,
          "a malformed power field falls back to zero without losing the other readings");
    check(parse_smi_meter_text("55, 10.0, 101\n", &m) && !m.util_valid,
          "an out-of-range utilization is treated as unknown, not as 0% idle");
    check(parse_smi_meter_text("55, nan, 5\n", &m) && m.power_w == 0.0,
          "a non-finite power value is rejected");
    check(!parse_smi_meter_text("", &m), "empty nvidia-smi output is a failed query");

    GpuProcList apps;
    parse_smi_compute_apps("1234, C:\\Windows\\app.exe\r\n5678, C:\\Program Files\\Game\\g.exe\r\n",
                           &apps);
    check(apps.names.size() == 2 && apps.names[0] == "C:\\Windows\\app.exe" &&
              apps.names[1] == "C:\\Program Files\\Game\\g.exe" && !apps.unidentified,
          "compute app rows keep process names after the first comma");
    parse_smi_compute_apps("42, \n", &apps);
    check(apps.unidentified && apps.names.empty(),
          "an unnamed process marks the compute app list unidentified");
    check(!gpu_clients_in_use({"C:\\Windows\\app.exe"}, {"app.exe"}),
          "a matching exclude pattern marks the client as excluded");
    check(gpu_clients_in_use({"C:\\Other\\game.exe"}, {"app.exe", ""}),
          "a non-matching client counts as GPU usage");
    check(!gpu_clients_in_use({}, {"app.exe"}), "an empty client list is not in use");
}

void test_power_backup() {
    const std::vector<cfc::PowerBackupEntry> entries = {
        {"11111111-2222-3333-4444-555555555555", 2, 3},
        {"aaaaaaaa-bbbb-cccc-dddd-eeeeeeeeeeee", 0, 1},
    };
    const std::string text = cfc::format_power_backup(entries);
    std::vector<cfc::PowerBackupEntry> parsed;
    check(cfc::parse_power_backup(text, &parsed) && parsed.size() == 2 &&
              parsed[0].scheme == entries[0].scheme && parsed[0].ac == 2 && parsed[0].dc == 3 &&
              parsed[1].scheme == entries[1].scheme && parsed[1].ac == 0 && parsed[1].dc == 1,
          "power backup text round-trips all entries");
    check(cfc::parse_power_backup("", &parsed) && parsed.empty(),
          "an empty backup file parses as no entries");
    check(!cfc::parse_power_backup("[[plan]]\nscheme = \"1111\"\nac = 2\n", &parsed) &&
              parsed.empty(),
          "an incomplete plan entry is dropped");
    check(!cfc::parse_power_backup("[[plan]]\nscheme = \"1111\"\nac = 2\ndc = x\n", &parsed) &&
              parsed.empty(),
          "a non-numeric dc value drops the entry");
    check(!cfc::parse_power_backup("[[plan]]\nscheme = \"bad scheme!\"\nac = 1\ndc = 2\n",
                                   &parsed) &&
              parsed.empty(),
          "a scheme with invalid characters drops the entry");
    check(!cfc::parse_power_backup(text + "[[plan]]\nscheme = \"9999\"\nac = 1\n", &parsed) &&
              parsed.size() == 2,
          "complete entries before a truncated one are still returned");
    check(cfc::parse_power_backup("[[plan]]\nscheme = \"1111\" # primary plan\nac = 2 # AC\n"
                                  "dc = 3 # DC\n",
                                  &parsed) &&
              parsed.size() == 1 && parsed[0].scheme == "1111" && parsed[0].ac == 2 &&
              parsed[0].dc == 3,
          "power backup values ignore trailing # comments");
}

void test_curve_validation() {
    const cfc::Curves ok = cfc::default_curves();
    check(cfc::validate_curves(ok), "default curves pass validation");
    cfc::Curves bad = ok;
    bad.up_rate = 0;
    check(!cfc::validate_curves(bad), "up_rate below 1 %/s is rejected");
    bad = ok;
    bad.interval_sec = 30;
    check(!cfc::validate_curves(bad), "interval outside 1-10 s is rejected");
    bad = ok;
    bad.tick_ms = 10;
    check(!cfc::validate_curves(bad), "tick_ms outside 50-1000 ms is rejected");
    bad = ok;
    bad.transition_c = 50;
    check(!cfc::validate_curves(bad), "transition hysteresis outside 0-20 C is rejected");
    bad = ok;
    bad.up_confirm_sec = -1;
    check(!cfc::validate_curves(bad), "negative upward confirmation window is rejected");
    bad = ok;
    bad.up_confirm_sec = 61;
    check(!cfc::validate_curves(bad), "upward confirmation window above 60 s is rejected");
    bad = ok;
    bad.cpu.points.clear();
    check(!cfc::validate_curves(bad), "an empty fan curve is rejected");
    bad = ok;
    bad.cpu.points = {{50, 30}, {40, 40}, {70, 60}};
    check(!cfc::validate_curves(bad), "non-ascending point temperatures are rejected");
    bad = ok;
    bad.gpu.points[0].second = 120;
    check(!cfc::validate_curves(bad), "a speed above 100% is rejected");
    bad = ok;
    bad.gpu.safety_temp = 130;
    check(!cfc::validate_curves(bad), "a safety temperature above 120 C is rejected");
}

void test_log_rotation(const std::filesystem::path& dir) {
    namespace fs = std::filesystem;
    std::error_code ec;
    const auto sub = dir / "log_rotation";
    fs::remove_all(sub, ec);
    fs::create_directories(sub, ec);
    const auto active = sub / "active.log";
    const auto backup = sub / "active.log.1";
    const auto exists = [&](const fs::path& p) { return fs::exists(p, ec); };
    const auto size = [&](const fs::path& p) {
        std::error_code e;
        const auto n = fs::file_size(p, e);
        return e ? std::uintmax_t{0} : n;
    };
    const auto write_fill = [&](const fs::path& p, std::size_t bytes, char fill) {
        std::ofstream f(p, std::ios::binary | std::ios::trunc);
        const std::string chunk(64 * 1024, fill);
        std::size_t left = bytes;
        while (left > 0) {
            const std::size_t n = left < chunk.size() ? left : chunk.size();
            f.write(chunk.data(), static_cast<std::streamsize>(n));
            left -= n;
        }
    };
    const std::string line(1000, 'L');

    // Existing file below the threshold: init must append without truncating,
    // and rotation must count the pre-existing bytes (900 KiB + ~160 KiB > 1 MiB).
    write_fill(active, 900 * 1024, 'A');
    cfc::init_log(active.string());
    check(exists(active) && !exists(backup) && size(active) == 900 * 1024,
          "log init keeps and appends to an existing under-threshold file");
    for (int i = 0; i < 160; ++i)
        cfc::log_line("INF", line);
    cfc::shutdown_log();
    check(exists(backup) && size(backup) > 1024 * 1024 && size(active) > 0 &&
              size(active) < 200 * 1024,
          "log rotation includes existing bytes: backup holds old log, new log restarts small");
    std::string content;
    cfc::read_file_utf8(backup.string(), &content);
    check(content.size() > 900 * 1024 && content.front() == 'A' &&
              content.find("INF") != std::string::npos,
          "rotated backup preserves the pre-existing and newly appended log text");

    // Existing file above the threshold rotates during init and starts empty.
    std::filesystem::remove(active, ec);
    std::filesystem::remove(backup, ec);
    write_fill(active, 1100 * 1024, 'C');
    cfc::init_log(active.string());
    check(exists(backup) && exists(active) && size(active) == 0,
          "log init rotates an existing over-threshold file and creates an empty active log");
    cfc::log_line("INF", "small append after init rotation");
    cfc::shutdown_log();
    cfc::read_file_utf8(active.string(), &content);
    check(content.find("small append after init rotation") != std::string::npos,
          "normal append writes to the active log without rotating again");

    // Normal append under the threshold preserves the existing log content.
    std::filesystem::remove(active, ec);
    std::filesystem::remove(backup, ec);
    write_fill(active, 32 * 1024, 'D');
    cfc::init_log(active.string());
    cfc::log_line("INF", "append marker under threshold");
    cfc::shutdown_log();
    cfc::read_file_utf8(active.string(), &content);
    check(!exists(backup) && content.size() > 32 * 1024 && content.front() == 'D' &&
              content.find("append marker under threshold") != std::string::npos,
          "log appends to an under-threshold file without truncating");

    // Rotation failure recovery: another handle denies delete/rename. Logging
    // must keep appending, back off instead of retrying per line, and rotate
    // successfully once the lock is released and the backoff is exceeded.
    std::filesystem::remove(active, ec);
    std::filesystem::remove(backup, ec);
    write_fill(active, 1000 * 1024, 'E');
    cfc::init_log(active.string());
    HANDLE blocker = ::CreateFileW(
        cfc::win_path_utf8(active.string()).c_str(), GENERIC_READ,
        FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL,
        nullptr);
    check(blocker != INVALID_HANDLE_VALUE,
          "log rotation failure test opens the log without delete sharing");
    for (int i = 0; i < 30; ++i)
        cfc::log_line("INF", line);
    for (int i = 0; i < 300; ++i)
        cfc::log_line("INF", line);
    if (blocker != INVALID_HANDLE_VALUE) {
        ::CloseHandle(blocker);
        blocker = INVALID_HANDLE_VALUE;
    }
    const bool stuck_without_backup = !exists(backup);
    for (int i = 0; i < 300; ++i)
        cfc::log_line("INF", line);
    cfc::shutdown_log();
    check(stuck_without_backup && exists(backup) && size(backup) > 1024 * 1024 &&
              size(active) > 0 && size(active) < 200 * 1024,
          "log rotation recovers after a locked-file failure once the lock is released");

    // External deletion while the log is open: rotation sees the missing file,
    // starts a fresh active log and does not create a backup from nothing.
    std::filesystem::remove(active, ec);
    std::filesystem::remove(backup, ec);
    write_fill(active, 900 * 1024, 'G');
    cfc::init_log(active.string());
    std::filesystem::remove(active, ec);
    const bool deleted_externally = !exists(active);
    for (int i = 0; i < 160; ++i)
        cfc::log_line("INF", line);
    cfc::shutdown_log();
    check(deleted_externally && exists(active) && !exists(backup) && size(active) > 0 &&
              size(active) < 200 * 1024,
          "log rotation recovers when the active log was deleted externally");

    // External replacement while the log is open: rotation moves the file that
    // now occupies the path to .1 and resumes logging in a fresh active file.
    std::filesystem::remove(active, ec);
    std::filesystem::remove(backup, ec);
    write_fill(active, 900 * 1024, 'H');
    cfc::init_log(active.string());
    std::filesystem::remove(active, ec);
    write_fill(active, 1024, 'R');
    const bool replaced_externally = exists(active) && size(active) == 1024;
    for (int i = 0; i < 160; ++i)
        cfc::log_line("INF", line);
    cfc::shutdown_log();
    check(replaced_externally && exists(backup) && size(backup) == 1024 &&
              size(active) > 0 && size(active) < 200 * 1024,
          "log rotation moves an externally replaced file aside and starts a fresh log");
    std::string replaced;
    cfc::read_file_utf8(backup.string(), &replaced);
    check(replaced.size() == 1024 && replaced.front() == 'R' && replaced.back() == 'R',
          "rotated backup contains the externally replaced content");

    cfc::init_log((dir / "cfc_test.log").string());
    fs::remove_all(sub, ec);
}

void test_utf8_paths(const std::filesystem::path& dir) {
    const std::filesystem::path sub = dir / L"中文 目录";
    std::error_code ec;
    std::filesystem::create_directories(sub, ec);
    const std::string path = cfc::to_utf8((sub / L"曲线 配置.toml").wstring());
    check(cfc::write_file_utf8(path, "hello 世界\n"),
          "write_file_utf8 creates a file under a non-ASCII path");
    check(cfc::file_exists_utf8(path), "file_exists_utf8 finds the non-ASCII file");
    std::string text;
    check(cfc::read_file_utf8(path, &text) && text == "hello 世界\n",
          "read_file_utf8 round-trips UTF-8 content");
    const std::string sibling = cfc::path_sibling_utf8(path, "curve.toml");
    check(sibling == cfc::to_utf8((sub / L"curve.toml").wstring()),
          "path_sibling_utf8 replaces the file name and keeps the directory");
    const cfc::Curves curves = cfc::default_curves();
    check(cfc::save_curves(sibling, curves),
          "save_curves writes curve.toml next to a non-ASCII config");
    auto loaded = cfc::load_curves(sibling);
    check(loaded.has_value() && loaded->cpu.points == curves.cpu.points &&
              loaded->gpu.points == curves.gpu.points,
          "load_curves reads back the saved non-ASCII curve file");
    const std::string renamed = cfc::path_sibling_utf8(path, "重命名.bin");
    check(cfc::move_file_replace_utf8(path, renamed) && cfc::file_exists_utf8(renamed) &&
              !cfc::file_exists_utf8(path),
          "move_file_replace_utf8 renames a non-ASCII file");

    // C-02: only a whole path component "." / ".." disables the \\?\ prefix;
    // ".cache" and "foo..bar" are ordinary names that still need long-path
    // support.
    check(cfc::win_path_utf8("C:/temp/foo..bar/curve.toml") ==
              L"\\\\?\\C:\\temp\\foo..bar\\curve.toml",
          "a foo..bar path component still receives the \\\\?\\ prefix");
    check(cfc::win_path_utf8("C:/temp/.cache/curve.toml") ==
              L"\\\\?\\C:\\temp\\.cache\\curve.toml",
          "a .cache path component still receives the \\\\?\\ prefix");
    check(cfc::win_path_utf8("C:/temp/a/../b.toml") == L"C:\\temp\\a\\..\\b.toml",
          "a real .. component is left unprefixed for Win32 normalization");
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
    test_config_updates(dir);
    test_curves(dir);
    test_fan_policy();
    test_fan_policy_release_clamp();
    test_dts();
    test_gpu_text();
    test_power_backup();
    test_curve_validation();
    test_log_rotation(dir);
    test_utf8_paths(dir);

    std::printf("\n%s (%d failure%s)\n", g_failures == 0 ? "PASS" : "FAIL", g_failures,
                g_failures == 1 ? "" : "s");
    return g_failures == 0 ? 0 : 1;
}
