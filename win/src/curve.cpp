#include "curve.hpp"

#include "log.hpp"

#include <toml.hpp>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <filesystem>
#include <fstream>

namespace cfc {
namespace {

constexpr int kMinPoints = 2;
constexpr int kMaxPoints = 32;

bool validate(const FanCurve& c, std::string_view name) {
    if (static_cast<int>(c.points.size()) < kMinPoints) {
        logf("[{}] a curve needs at least {} points", name, kMinPoints);
        return false;
    }
    if (static_cast<int>(c.points.size()) > kMaxPoints) {
        logf("[{}] a curve can have at most {} points, got {}", name, kMaxPoints,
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
    if (c.safety_temp < 0 || c.safety_temp > 120) {
        logf("[{}] safety_temp {} is outside 0-120 C", name, c.safety_temp);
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
        c.points.emplace_back(static_cast<int>(*temp), static_cast<int>(*speed));
    }
    if (auto s = t["safety_temp"].value<int64_t>())
        c.safety_temp = static_cast<int>(*s);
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

} // namespace

void FanCurve::ensure_cache_() const {
    if (cached_points_.size() == points.size() &&
        std::equal(points.begin(), points.end(), cached_points_.begin()))
        return;

    cached_points_ = points;
    const std::size_t n = points.size();
    cached_segments_.clear();
    if (n < 2)
        return;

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
    cached_segments_.resize(n - 1);
    for (std::size_t i = 0; i + 1 < n; i++)
        cached_segments_[i] = {h[i], m[i], m[i + 1]};
}

double FanCurve::speed_at_f(double temp_c) const {
    if (points.empty())
        return 0.0;
    if (points.size() == 1)
        return points.front().second;
    if (temp_c <= points.front().first)
        return points.front().second;
    if (temp_c >= points.back().first)
        return points.back().second;

    ensure_cache_();

    std::size_t i = 0;
    while (i + 1 < cached_segments_.size() && temp_c > points[i + 1].first)
        i++;

    const Segment& segment = cached_segments_[i];
    const double t = (temp_c - points[i].first) / segment.h;
    const double t2 = t * t;
    const double t3 = t2 * t;
    const double y = (2.0 * t3 - 3.0 * t2 + 1.0) * points[i].second +
                     (t3 - 2.0 * t2 + t) * segment.h * segment.m0 +
                     (-2.0 * t3 + 3.0 * t2) * points[i + 1].second +
                     (t3 - t2) * segment.h * segment.m1;
    return std::clamp(y, 0.0, 100.0);
}

int FanCurve::speed_at(int temp_c) const {
    return static_cast<int>(std::lround(speed_at_f(static_cast<double>(temp_c))));
}

Curves default_curves() {
    Curves c;
    c.enabled = true;
    c.interval_sec = 2;
    c.transition_c = 3;
    c.up_rate = 10;
    c.down_rate = 10;
    c.rate_limit = true;
    c.tick_ms = 200;
    c.show_rpm = false;
    c.show_power = false;
    // Values taken from the reference table: a smooth rise from 0% at 30 C to
    // 100% at 100 C, with the CPU curve a little quieter than the GPU one.
    c.cpu.points = {{30, 0},   {45, 15}, {50, 20}, {55, 26}, {60, 35}, {65, 45},
                    {70, 58},  {75, 69}, {80, 82}, {85, 88}, {90, 95}, {100, 100}};
    c.gpu.points = {{30, 0},   {45, 15}, {50, 23}, {55, 30}, {60, 38}, {65, 45},
                    {70, 58},  {75, 70}, {80, 82}, {85, 95}, {90, 100}, {100, 100}};
    c.cpu.safety_temp = 95;
    c.gpu.safety_temp = 95;
    return c;
}

std::optional<Curves> load_curves(const std::string& path) {
    std::error_code ec;
    if (!std::filesystem::exists(path, ec)) {
        const Curves defaults = default_curves();
        if (!save_curves(path, defaults)) {
            errorf("cannot create {}", path);
            return std::nullopt;
        }
        logf("no curve file at {}, wrote the default curve", path);
        return defaults;
    }

    toml::table root;
    try {
        root = toml::parse_file(path);
    } catch (const toml::parse_error& e) {
        errorf("cannot parse {}: {}", path, std::string_view{e.description()});
        return std::nullopt;
    }

    Curves c;
    if (auto ev = root["enabled"].value<bool>(); ev && root["enabled"].is_boolean())
        c.enabled = *ev;

    if (auto iv = root["interval"].value<int64_t>())
        c.interval_sec = static_cast<int>(*iv);
    if (auto tv = root["transition"].value<int64_t>())
        c.transition_c = static_cast<int>(*tv);
    if (auto uv = root["up_rate"].value<int64_t>())
        c.up_rate = static_cast<int>(*uv);
    if (auto dv = root["down_rate"].value<int64_t>())
        c.down_rate = static_cast<int>(*dv);
    if (auto rl = root["rate_limit"].value<bool>(); rl && root["rate_limit"].is_boolean())
        c.rate_limit = *rl;
    if (auto kv = root["tick_ms"].value<int64_t>())
        c.tick_ms = static_cast<int>(*kv);
    // Older files used one flag for both; honour it, then let the newer keys win.
    if (auto sv = root["show_details"].value<bool>(); sv && root["show_details"].is_boolean()) {
        c.show_rpm = *sv;
        c.show_power = *sv;
    }
    if (auto rv = root["show_rpm"].value<bool>(); rv && root["show_rpm"].is_boolean())
        c.show_rpm = *rv;
    if (auto pv = root["show_power"].value<bool>(); pv && root["show_power"].is_boolean())
        c.show_power = *pv;
    if (auto v = root["show_pch"].value<bool>(); v && root["show_pch"].is_boolean())
        c.show_pch = *v;
    if (auto v = root["show_disk"].value<bool>(); v && root["show_disk"].is_boolean())
        c.show_disk = *v;
    if (auto v = root["pch_refresh_ms"].value<int64_t>())
        c.pch_refresh_ms = static_cast<int>(*v);
    if (auto v = root["disk_refresh_ms"].value<int64_t>())
        c.disk_refresh_ms = static_cast<int>(*v);

    // Files written before settings_version existed carry the old default
    // (both shown). Apply the new default once, so updating actually hides the
    // rows instead of preserving the old implicit choice.
    if (!root.contains("settings_version")) {
        c.show_rpm = false;
        c.show_power = false;
    }

    if (c.interval_sec < 1 || c.interval_sec > 10) {
        errorf("{}: interval must be 1-10 s, got {}", path, c.interval_sec);
        return std::nullopt;
    }
    if (c.transition_c < 0 || c.transition_c > 20) {
        errorf("{}: transition must be 0-20 C, got {}", path, c.transition_c);
        return std::nullopt;
    }
    if (c.up_rate < 1 || c.up_rate > 100 || c.down_rate < 1 || c.down_rate > 100) {
        errorf("{}: up_rate/down_rate must be 1-100 %/s, got {}/{}", path, c.up_rate,
               c.down_rate);
        return std::nullopt;
    }
    if (c.tick_ms < 50 || c.tick_ms > 1000) {
        errorf("{}: tick_ms must be 50-1000 ms, got {}", path, c.tick_ms);
        return std::nullopt;
    }
    if (c.pch_refresh_ms < 500 || c.pch_refresh_ms > 60000 || c.disk_refresh_ms < 500 ||
        c.disk_refresh_ms > 60000) {
        errorf("{}: pch_refresh_ms/disk_refresh_ms must be 500-60000", path);
        return std::nullopt;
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
    return c;
}

bool save_curves(const std::string& path, const Curves& curves) {
    if (!validate(curves.cpu, "cpu") || !validate(curves.gpu, "gpu"))
        return false;
    if (curves.interval_sec < 1 || curves.interval_sec > 10)
        return false;
    if (curves.transition_c < 0 || curves.transition_c > 20)
        return false;
    if (curves.up_rate < 1 || curves.up_rate > 100 || curves.down_rate < 1 ||
        curves.down_rate > 100)
        return false;
    if (curves.tick_ms < 50 || curves.tick_ms > 1000)
        return false;

    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    if (!out)
        return false;

    out << "# ClevoFanControl 风扇曲线（由界面保存，也可手动编辑）\n"
           "# points = [[温度 °C, 转速 %], ...]，温度必须严格升序；\n"
           "# 温度达到 safety_temp 时强制 100%。enabled=false 则使用 config.toml 的原始算法。\n";
    out << "enabled = " << (curves.enabled ? "true" : "false") << "\n";
    out << "settings_version = 2\n";
    out << "interval = " << curves.interval_sec << "\n";
    out << "transition = " << curves.transition_c << "\n";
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
    return static_cast<bool>(out);
}

} // namespace cfc
