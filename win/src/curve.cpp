#include "curve.hpp"

#include "config_util.hpp"
#include "log.hpp"
#include "platform.hpp"

#include <toml.hpp>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <ctime>
#include <sstream>

namespace cfc {
namespace {

constexpr int kMinPoints = 2;

bool validate(const FanCurve& c, std::string_view name) {
    if (static_cast<int>(c.points.size()) < kMinPoints) {
        logf("[{}] a curve needs at least {} points", name, kMinPoints);
        return false;
    }
    if (static_cast<int>(c.points.size()) > kMaxCurvePoints) {
        logf("[{}] a curve can have at most {} points, got {}", name, kMaxCurvePoints,
             c.points.size());
        return false;
    }
    for (std::size_t i = 0; i < c.points.size(); i++) {
        const auto& [temp, speed] = c.points[i];
        if (temp < 0 || temp > 120) {
            logf("[{}] point {} temperature {} is outside 0-120 C", name, i, temp);
            return false;
        }
        if (speed < 0 || speed > 100) {
            logf("[{}] point {} speed {} is outside 0-100%", name, i, speed);
            return false;
        }
        if (i > 0 && temp <= c.points[i - 1].first) {
            logf("[{}] point temperatures must be strictly ascending", name);
            return false;
        }
    }
    // safety_temp is deliberately a positive range: 0 would read as "always at or
// above safety", forcing 100% forever. The editor uses the same 30-120 limit.
    if (c.safety_temp < 30 || c.safety_temp > 120) {
        logf("[{}] safety_temp {} is outside 30-120 C", name, c.safety_temp);
        return false;
    }
    return true;
}

std::optional<FanCurve> parse_curve(const toml::table& t, std::string_view name) {
    FanCurve c;
    auto* arr = t["points"].as_array();
    if (!arr)
        return std::nullopt;
    for (const auto& node : *arr) {
        auto* pair = node.as_array();
        if (!pair || pair->size() != 2)
            return std::nullopt;
        auto temp = (*pair)[0].value<int64_t>();
        auto speed = (*pair)[1].value<int64_t>();
        if (!temp || !speed)
            return std::nullopt;
        const auto checked_temp = checked_int(*temp, 0, 120);
        const auto checked_speed = checked_int(*speed, 0, 100);
        if (!checked_temp || !checked_speed) {
            logf("[{}] curve point is outside temperature 0-120 C or speed 0-100%", name);
            return std::nullopt;
        }
        c.points.emplace_back(*checked_temp, *checked_speed);
    }
    if (t.contains("safety_temp")) {
        const auto raw = t["safety_temp"].value<int64_t>();
        const auto checked = raw ? checked_int(*raw, 30, 120) : std::nullopt;
        if (!checked) {
            logf("[{}] safety_temp must be an integer within 30-120 C", name);
            return std::nullopt;
        }
        c.safety_temp = *checked;
    }
    if (!validate(c, name))
        return std::nullopt;
    return c;
}

void write_curve(std::ostream& out, const char* name, const FanCurve& c) {
    out << "\n[" << name << "]\n";
    out << "safety_temp = " << c.safety_temp << "\n";
    out << "points = [";
    for (std::size_t i = 0; i < c.points.size(); i++) {
        if (i)
            out << ", ";
        out << "[" << c.points[i].first << ", " << c.points[i].second << "]";
    }
    out << "]\n";
}

bool read_optional_bool(const toml::table& t, std::string_view key, bool& out) {
    if (!t.contains(key))
        return true;
    if (!t[key].is_boolean()) {
        logf("curve.toml: '{}' must be a boolean", key);
        return false;
    }
    out = *t[key].value<bool>();
    return true;
}

bool read_optional_int(const toml::table& t, std::string_view key, int low, int high, int& out) {
    if (!t.contains(key))
        return true;
    const auto raw = t[key].value<int64_t>();
    const auto checked = raw ? checked_int(*raw, low, high) : std::nullopt;
    if (!checked) {
        logf("curve.toml: '{}' must be an integer within {}-{}", key, low, high);
        return false;
    }
    out = *checked;
    return true;
}

bool parse_assist(const toml::table& t, FanAssistConfig& c) {
    const bool ok =
        read_optional_bool(t, "enabled", c.enabled) &&
        read_optional_bool(t, "cpu_to_gpu", c.cpu_to_gpu) &&
        read_optional_bool(t, "gpu_to_cpu", c.gpu_to_cpu) &&
        read_optional_int(t, "cpu_temp_trigger", 0, 120, c.cpu_temp_trigger) &&
        read_optional_int(t, "gpu_temp_trigger", 0, 120, c.gpu_temp_trigger) &&
        read_optional_int(t, "cpu_duty_trigger", 1, 100, c.cpu_duty_trigger) &&
        read_optional_int(t, "gpu_duty_trigger", 1, 100, c.gpu_duty_trigger) &&
        read_optional_int(t, "gpu_assist_max_temp", 0, 120, c.gpu_assist_max_temp) &&
        read_optional_int(t, "cpu_assist_max_temp", 0, 120, c.cpu_assist_max_temp) &&
        read_optional_int(t, "level2_duty", 1, 100, c.level2_duty) &&
        read_optional_int(t, "level3_duty", 1, 100, c.level3_duty) &&
        read_optional_int(t, "cpu_to_gpu_level1", 0, 50, c.cpu_to_gpu_level1) &&
        read_optional_int(t, "cpu_to_gpu_level2", 0, 50, c.cpu_to_gpu_level2) &&
        read_optional_int(t, "cpu_to_gpu_level3", 0, 50, c.cpu_to_gpu_level3) &&
        read_optional_int(t, "gpu_to_cpu_level1", 0, 50, c.gpu_to_cpu_level1) &&
        read_optional_int(t, "gpu_to_cpu_level2", 0, 50, c.gpu_to_cpu_level2) &&
        read_optional_int(t, "gpu_to_cpu_level3", 0, 50, c.gpu_to_cpu_level3) &&
        read_optional_int(t, "trigger_delay_ms", 0, 600000, c.trigger_delay_ms) &&
        read_optional_int(t, "release_delay_ms", 0, 600000, c.release_delay_ms) &&
        read_optional_int(t, "release_hysteresis", 0, 30, c.release_hysteresis);
    if (!ok || !valid_fan_assist(c)) {
        log("curve.toml: [fan_assist] is invalid (check level ordering and thresholds)");
        return false;
    }
    return true;
}

bool parse_force_cooling(const toml::table& t, ForceCoolingConfig& c) {
    // v2.12 and earlier wrote separate cpu_temp/gpu_temp/hysteresis/delay keys.
    // They are intentionally ignored: v2.13 uses one target_temp and removes
    // those timers. A subsequent save rewrites the section in the new form.
    const bool ok = read_optional_bool(t, "enabled", c.enabled) &&
                    read_optional_int(t, "target_temp", 0, 150, c.target_temp);
    if (!ok || !valid_force_cooling(c)) {
        log("curve.toml: [force_cooling] is invalid");
        return false;
    }
    return true;
}

} // namespace

std::vector<FanCurve::Segment> FanCurve::compute_segments_() const {
    std::vector<Segment> segments;
    const std::size_t n = points.size();
    if (n < 2)
        return segments;

    std::vector<double> h(n - 1), delta(n - 1);
    for (std::size_t i = 0; i + 1 < n; i++) {
        h[i] = static_cast<double>(points[i + 1].first - points[i].first);
        delta[i] = (points[i + 1].second - points[i].second) / h[i];
    }

    // Fritsch-Carlson tangents: smooth, monotone, no overshoot between points.
    std::vector<double> m(n);
    m[0] = delta[0];
    m[n - 1] = delta[n - 2];
    for (std::size_t i = 1; i + 1 < n; i++) {
        if (delta[i - 1] * delta[i] <= 0.0) {
            m[i] = 0.0; // local extremum: keep the curve flat
        } else {
            const double w1 = 2.0 * h[i] + h[i - 1];
            const double w2 = h[i] + 2.0 * h[i - 1];
            m[i] = (w1 + w2) / (w1 / delta[i - 1] + w2 / delta[i]);
        }
    }
    for (std::size_t i = 0; i + 1 < n; i++) {
        if (delta[i] == 0.0) {
            m[i] = 0.0;
            m[i + 1] = 0.0;
            continue;
        }
        const double a = m[i] / delta[i];
        const double b = m[i + 1] / delta[i];
        const double magnitude = a * a + b * b;
        if (magnitude > 9.0) { // limit the tangent to keep monotonicity
            const double scale = 3.0 / std::sqrt(magnitude);
            m[i] = scale * a * delta[i];
            m[i + 1] = scale * b * delta[i];
        }
    }
    segments.resize(n - 1);
    for (std::size_t i = 0; i + 1 < n; i++)
        segments[i] = {h[i], m[i], m[i + 1]};
    return segments;
}

void FanCurve::rebuild_cache() const {
    if (cached_points_ == points &&
        (points.size() < 2 || cached_segments_.size() + 1 == points.size()))
        return;
    cached_points_ = points;
    cached_segments_ = compute_segments_();
}

double FanCurve::speed_with_segments_(double temp_c,
                                     const std::vector<Segment>& segments) const {
    if (segments.size() + 1 != points.size())
        return 0.0;

    std::size_t i = 0;
    while (i + 1 < segments.size() && temp_c > points[i + 1].first)
        i++;
    if (i >= segments.size())
        return points.back().second;

    const Segment& segment = segments[i];
    const double t = (temp_c - points[i].first) / segment.h;
    const double t2 = t * t;
    const double t3 = t2 * t;
    const double y = (2.0 * t3 - 3.0 * t2 + 1.0) * points[i].second +
                     (t3 - 2.0 * t2 + t) * segment.h * segment.m0 +
                     (-2.0 * t3 + 3.0 * t2) * points[i + 1].second +
                     (t3 - t2) * segment.h * segment.m1;
    return std::clamp(y, 0.0, 100.0);
}

double FanCurve::speed_at_f(double temp_c) const {
    if (points.empty())
        return 0.0;
    // Reject NaN/inf before any comparison or lround (domain error).
    if (!std::isfinite(temp_c))
        return points.front().second;
    if (points.size() == 1)
        return points.front().second;
    if (temp_c <= points.front().first)
        return points.front().second;
    if (temp_c >= points.back().first)
        return points.back().second;

    // Runtime callers only read the prepared cache. If a curve was edited
    // without rebuilding yet, use a local temporary rather than writing to the
    // shared FanCurve object from this const evaluation path.
    if (cached_points_ == points && cached_segments_.size() + 1 == points.size())
        return speed_with_segments_(temp_c, cached_segments_);
    const std::vector<Segment> local = compute_segments_();
    return speed_with_segments_(temp_c, local);
}

int FanCurve::speed_at(int temp_c) const {
    return static_cast<int>(std::lround(speed_at_f(static_cast<double>(temp_c))));
}

namespace {

bool is_curve_table_temp(int temp) {
    for (const int table_temp : kCurveTableTemps) {
        if (table_temp == temp)
            return true;
    }
    return false;
}

bool curve_has_point(const FanCurve& curve, int temp) {
    for (const auto& [point_temp, speed] : curve.points) {
        (void)speed;
        if (point_temp == temp)
            return true;
    }
    return false;
}

} // namespace

int missing_curve_table_points(const FanCurve& curve) {
    int missing = 0;
    for (const int table_temp : kCurveTableTemps) {
        if (!curve_has_point(curve, table_temp))
            ++missing;
    }
    return missing;
}

int synced_curve_point_count(const FanCurve& curve) {
    return static_cast<int>(curve.points.size()) + missing_curve_table_points(curve);
}

bool set_curve_point_checked(FanCurve& curve, int temp, int speed) {
    speed = std::clamp(speed, 0, 100);
    for (auto& [point_temp, point_speed] : curve.points) {
        if (point_temp == temp) {
            point_speed = speed;
            return true;
        }
    }
    // Adding a fixed table temperature consumes one reserved slot, so the
    // synced count is unchanged; adding any other temperature needs one spare
    // slot beyond the still-missing table rows.
    const int missing = missing_curve_table_points(curve);
    const int after_add = static_cast<int>(curve.points.size()) + 1 + missing -
                          (is_curve_table_temp(temp) ? 1 : 0);
    if (after_add > kMaxCurvePoints)
        return false;
    curve.points.emplace_back(temp, speed);
    std::sort(curve.points.begin(), curve.points.end(),
              [](const auto& a, const auto& b) { return a.first < b.first; });
    return true;
}

Curves default_curves() {
    Curves c;
    c.interval_sec = 2;
    c.transition_c = 3;
    c.up_confirm_sec = 6;
    c.up_rate = 10;
    c.down_rate = 10;
    c.rate_limit = true;
    c.tick_ms = 200;
    c.show_rpm = false;
    c.show_power = false;
    // Smooth rises with an 8% floor at 30 C. Both reach 100% at 100 C, while
    // the default GPU curve reaches 100% earlier, at 87 C.
    c.cpu.points = {{30, 8},   {45, 15}, {50, 20}, {55, 26}, {60, 35}, {65, 45},
                    {70, 58},  {75, 69}, {80, 82}, {85, 88}, {90, 95}, {100, 100}};
    c.gpu.points = {{30, 8},   {45, 15}, {50, 23}, {55, 30}, {60, 38}, {65, 45},
                    {70, 58},  {75, 70}, {80, 82}, {85, 95}, {87, 100}, {100, 100}};
    c.cpu.safety_temp = 95;
    c.gpu.safety_temp = 87; // force 100% immediately from 87 C, matching the default GPU curve peak
    c.cpu.rebuild_cache();
    c.gpu.rebuild_cache();
    return c;
}

std::optional<Curves> load_curves(const std::string& path, std::string* migration_warning) {
    if (!file_exists_utf8(path)) {
        const Curves defaults = default_curves();
        if (!save_curves(path, defaults)) {
            errorf("cannot create {}", path);
            return std::nullopt;
        }
        logf("no curve file at {}, wrote the default curve", path);
        return defaults;
    }

    std::string text;
    if (!read_file_utf8(path, &text)) {
        errorf("cannot read {}", path);
        return std::nullopt;
    }
    toml::table root;
    try {
        root = toml::parse(text, path);
    } catch (const toml::parse_error& e) {
        errorf("cannot parse {}: {}", path, std::string_view{e.description()});
        return std::nullopt;
    }

    Curves c;
    bool legacy_disabled = false;
    if (auto ev = root["enabled"].value<bool>(); ev && root["enabled"].is_boolean())
        legacy_disabled = !*ev;

    // Older files used one flag for both; apply it before the newer keys so
    // explicit show_rpm/show_power values win when both are present.
    if (auto sv = root["show_details"].value<bool>(); sv && root["show_details"].is_boolean()) {
        c.show_rpm = *sv;
        c.show_power = *sv;
    }
    if (!read_optional_int(root, "interval", 1, 10, c.interval_sec) ||
        !read_optional_int(root, "transition", 0, 20, c.transition_c) ||
        !read_optional_int(root, "up_confirm_sec", 0, 60, c.up_confirm_sec) ||
        !read_optional_int(root, "up_rate", 1, 100, c.up_rate) ||
        !read_optional_int(root, "down_rate", 1, 100, c.down_rate) ||
        !read_optional_bool(root, "rate_limit", c.rate_limit) ||
        !read_optional_int(root, "tick_ms", 50, 1000, c.tick_ms) ||
        !read_optional_bool(root, "show_rpm", c.show_rpm) ||
        !read_optional_bool(root, "show_power", c.show_power) ||
        !read_optional_bool(root, "show_pch", c.show_pch) ||
        !read_optional_bool(root, "show_disk", c.show_disk) ||
        !read_optional_int(root, "pch_refresh_ms", 500, 60000, c.pch_refresh_ms) ||
        !read_optional_int(root, "disk_refresh_ms", 500, 60000, c.disk_refresh_ms)) {
        errorf("{} contains an out-of-range or mistyped setting", path);
        return std::nullopt;
    }

    // Files written before settings_version existed carry the old default
    // (both shown). Apply the new default once, so updating actually hides the
    // rows instead of preserving the old implicit choice.
    if (!root.contains("settings_version")) {
        c.show_rpm = false;
        c.show_power = false;
    }

    auto* cpu = root["cpu"].as_table();
    auto* gpu = root["gpu"].as_table();
    if (!cpu || !gpu) {
        errorf("{} needs [cpu] and [gpu] tables", path);
        return std::nullopt;
    }
    auto pc = parse_curve(*cpu, "cpu");
    auto pg = parse_curve(*gpu, "gpu");
    if (!pc || !pg) {
        errorf("{} contains an invalid curve", path);
        return std::nullopt;
    }
    c.cpu = std::move(*pc);
    c.gpu = std::move(*pg);

    if (root.contains("fan_assist")) {
        const auto* assist = root["fan_assist"].as_table();
        if (!assist || !parse_assist(*assist, c.fan_assist)) {
            errorf("{} contains an invalid [fan_assist] section", path);
            return std::nullopt;
        }
    }
    if (root.contains("force_cooling")) {
        const auto* force = root["force_cooling"].as_table();
        if (!force || !parse_force_cooling(*force, c.force_cooling)) {
            errorf("{} contains an invalid [force_cooling] section", path);
            return std::nullopt;
        }
    }
    // v2.15 changes the quick-cool target from the old 87 C default to 60 C.
    // v2 files were written when 87 C was the built-in default; migrate them
    // once so an existing installation does not silently keep the old target.
    // Files saved from v2.15 onward carry settings_version=3 and keep the
    // user's chosen value.
    if (root.contains("force_cooling")) {
        std::int64_t version = 0;
        if (auto v = root["settings_version"].value<std::int64_t>();
            v && root["settings_version"].is_integer())
            version = *v;
        if (version < 3)
            c.force_cooling.target_temp = 60;
    }
    // Prepare interpolation caches while this object is still local to the
    // caller. The engine shares it with sampler/fan threads only after this.
    c.cpu.rebuild_cache();
    c.gpu.rebuild_cache();
    if (legacy_disabled) {
        // v2.17 removes the original control law. Preserve a byte-for-byte copy
        // before rewriting an explicitly disabled legacy curve to curve-only.
        // Never overwrite or silently replace an existing backup: numbered
        // slots are scanned to a high bound, then a timestamp suffix is appended.
        const std::string base = path + ".pre-v2.17.bak";
        std::string backup;
        if (!file_exists_utf8(base)) {
            backup = base;
        } else {
            for (int n = 1; n < 1000; ++n) {
                std::string candidate = base + "." + std::to_string(n);
                if (!file_exists_utf8(candidate)) {
                    backup = std::move(candidate);
                    break;
                }
            }
            if (backup.empty()) {
                char stamp[32]{};
                const std::time_t now = std::time(nullptr);
                std::tm tm{};
                localtime_s(&tm, &now);
                std::strftime(stamp, sizeof(stamp), "%Y%m%d-%H%M%S", &tm);
                backup = base + "." + stamp;
                for (int n = 1; file_exists_utf8(backup); ++n)
                    backup = base + "." + stamp + "-" + std::to_string(n);
            }
        }
        // Fail instead of overwriting if another process races us to the name.
        const bool backed_up = copy_file_new_utf8(path, backup);
        if (backed_up) {
            if (save_curves(path, c)) {
                logf("curve.toml used removed enabled=false mode; backup saved to {} and migrated to curve-only control",
                     backup);
            } else {
                // Do not leave a fresh backup behind on every startup against a
                // read-only/unwritable curve.toml: remove the copy we just made,
                // keep the original, and tell the user what to fix.
                remove_file_utf8(backup);
                const bool readonly = is_readonly_file_utf8(path);
                std::string msg =
                    readonly ? "curve.toml 具有只读属性，无法完成 v2.17 曲线迁移；请取消文件只读后重新加载。本次运行临时按曲线配置控制"
                             : "curve.toml 无法写回（磁盘只读或无权限），本次运行临时按曲线配置控制；请检查文件权限后重新加载";
                errorf("{}", msg);
                if (migration_warning)
                    *migration_warning = std::move(msg);
            }
        } else {
            std::string msg =
                "curve.toml 旧版关闭模式迁移失败：无法写入备份文件；本次运行临时按曲线配置控制";
            errorf("{}", msg);
            if (migration_warning)
                *migration_warning = std::move(msg);
        }
    }
    return c;
}

bool validate_curves(const Curves& curves) {
    if (!validate(curves.cpu, "cpu") || !validate(curves.gpu, "gpu"))
        return false;
    if (curves.interval_sec < 1 || curves.interval_sec > 10) {
        logf("curve: interval {} is outside 1-10 s", curves.interval_sec);
        return false;
    }
    if (curves.transition_c < 0 || curves.transition_c > 20) {
        logf("curve: transition {} is outside 0-20 C", curves.transition_c);
        return false;
    }
    if (curves.up_confirm_sec < 0 || curves.up_confirm_sec > 60) {
        logf("curve: up_confirm_sec {} is outside 0-60 s", curves.up_confirm_sec);
        return false;
    }
    if (curves.up_rate < 1 || curves.up_rate > 100 || curves.down_rate < 1 ||
        curves.down_rate > 100) {
        logf("curve: up_rate/down_rate {}/{} is outside 1-100 %/s", curves.up_rate,
             curves.down_rate);
        return false;
    }
    if (curves.tick_ms < 50 || curves.tick_ms > 1000) {
        logf("curve: tick_ms {} is outside 50-1000 ms", curves.tick_ms);
        return false;
    }
    if (curves.pch_refresh_ms < 500 || curves.pch_refresh_ms > 60000 ||
        curves.disk_refresh_ms < 500 || curves.disk_refresh_ms > 60000) {
        logf("curve: pch_refresh_ms/disk_refresh_ms {}/{} is outside 500-60000 ms",
             curves.pch_refresh_ms, curves.disk_refresh_ms);
        return false;
    }
    if (!valid_fan_assist(curves.fan_assist)) {
        log("curve: [fan_assist] is invalid (check level ordering and thresholds)");
        return false;
    }
    if (!valid_force_cooling(curves.force_cooling)) {
        log("curve: [force_cooling] is invalid");
        return false;
    }
    return true;
}

bool save_curves(const std::string& path, const Curves& curves) {
    if (!validate_curves(curves))
        return false;

    std::ostringstream out;
    out << "# ClevoFanControl 风扇曲线（由界面保存，也可手动编辑）\n"
           "# points = [[温度 °C, 转速 %], ...]，温度必须严格升序；\n"
           "# 温度达到 safety_temp 时强制 100%。\n";
    out << "settings_version = 5\n";
    out << "interval = " << curves.interval_sec << "\n";
    out << "transition = " << curves.transition_c << "\n";
    out << "up_confirm_sec = " << curves.up_confirm_sec << "\n";
    out << "up_rate = " << curves.up_rate << "\n";
    out << "down_rate = " << curves.down_rate << "\n";
    out << "rate_limit = " << (curves.rate_limit ? "true" : "false") << "\n";
    out << "tick_ms = " << curves.tick_ms << "\n";
    out << "show_rpm = " << (curves.show_rpm ? "true" : "false") << "\n";
    out << "show_power = " << (curves.show_power ? "true" : "false") << "\n";
    out << "show_pch = " << (curves.show_pch ? "true" : "false") << "\n";
    out << "show_disk = " << (curves.show_disk ? "true" : "false") << "\n";
    out << "pch_refresh_ms = " << curves.pch_refresh_ms << "\n";
    out << "disk_refresh_ms = " << curves.disk_refresh_ms << "\n";
    write_curve(out, "cpu", curves.cpu);
    write_curve(out, "gpu", curves.gpu);
    const auto& a = curves.fan_assist;
    out << "\n[fan_assist]\n";
    out << "enabled = " << (a.enabled ? "true" : "false") << "\n";
    out << "cpu_to_gpu = " << (a.cpu_to_gpu ? "true" : "false") << "\n";
    out << "gpu_to_cpu = " << (a.gpu_to_cpu ? "true" : "false") << "\n";
    out << "cpu_temp_trigger = " << a.cpu_temp_trigger << "\n";
    out << "gpu_temp_trigger = " << a.gpu_temp_trigger << "\n";
    out << "cpu_duty_trigger = " << a.cpu_duty_trigger << "\n";
    out << "gpu_duty_trigger = " << a.gpu_duty_trigger << "\n";
    out << "gpu_assist_max_temp = " << a.gpu_assist_max_temp << "\n";
    out << "cpu_assist_max_temp = " << a.cpu_assist_max_temp << "\n";
    out << "level2_duty = " << a.level2_duty << "\n";
    out << "level3_duty = " << a.level3_duty << "\n";
    out << "cpu_to_gpu_level1 = " << a.cpu_to_gpu_level1 << "\n";
    out << "cpu_to_gpu_level2 = " << a.cpu_to_gpu_level2 << "\n";
    out << "cpu_to_gpu_level3 = " << a.cpu_to_gpu_level3 << "\n";
    out << "gpu_to_cpu_level1 = " << a.gpu_to_cpu_level1 << "\n";
    out << "gpu_to_cpu_level2 = " << a.gpu_to_cpu_level2 << "\n";
    out << "gpu_to_cpu_level3 = " << a.gpu_to_cpu_level3 << "\n";
    out << "trigger_delay_ms = " << a.trigger_delay_ms << "\n";
    out << "release_delay_ms = " << a.release_delay_ms << "\n";
    out << "release_hysteresis = " << a.release_hysteresis << "\n";
    const auto& f = curves.force_cooling;
    out << "\n[force_cooling]\n";
    out << "enabled = " << (f.enabled ? "true" : "false") << "\n";
    out << "target_temp = " << f.target_temp << "\n";

    // Write a sibling temp file (wide API, flushes), then atomically replace the
    // destination. Appending ".tmp" keeps the rename on the same volume.
    const std::string temp_path = path + ".tmp";
    if (!write_file_utf8(temp_path, out.str())) {
        errorf("cannot create temporary curve file {}", temp_path);
        return false;
    }
    if (!move_file_replace_utf8(temp_path, path)) {
        const DWORD error = ::GetLastError();
        errorf("cannot atomically replace {} with {} (Windows error {})", path, temp_path,
               error);
        remove_file_utf8(temp_path);
        return false;
    }
    return true;
}

} // namespace cfc
