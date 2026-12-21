#include "config.hpp"

#include "config_util.hpp"
#include "control_law.hpp"
#include "log.hpp"

#include <toml.hpp>

#include <cerrno>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>

namespace cfc {
namespace {

constexpr int kMinIntervalMs = 100; // below this the EC is driven too fast
constexpr int kMaxIntervalMs = 3600 * 1000; // one hour is already a dead control loop
constexpr double kMinIntervalSec = kMinIntervalMs / 1000.0;
constexpr double kMaxIntervalSec = kMaxIntervalMs / 1000.0;

// Upper bounds are deliberately generous but keep every later int operation out
// of overflow range. Values are checked while still int64_t/double.
constexpr int kMaxTargetTempOffset = 50;
constexpr int kMaxCtrlStep = 100;
constexpr int kMaxMinSpeedPowerW = 100000;
constexpr std::size_t kMaxMinSpeedEntries = 256;
constexpr int64_t kMaxGpuSleepDelaySec = 86400;

// Default configuration, materialised at build time from win/config.toml by
// build.ps1 into default_config.inc (a plain byte array). The Linux build uses
// #embed for the same job; generating the array keeps the build independent of
// the compiler's C++26 support.
const unsigned char kDefaultConfig[] = {
#include "default_config.inc"
};

bool write_default_config(const std::string& path) {
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    if (!out)
        return false;
    out.write(reinterpret_cast<const char*>(kDefaultConfig),
              static_cast<std::streamsize>(sizeof(kDefaultConfig)));
    return static_cast<bool>(out);
}

// The sampler runs nvidia-smi, so its period has a higher floor than the fan
// control period.
constexpr int kMinDetectIntervalMs = 500;
constexpr double kMinDetectIntervalSec = kMinDetectIntervalMs / 1000.0;

std::optional<FanParams> parse_fan(const toml::table& t, std::string_view name) {
    FanParams p;

    auto fail = [&](std::string_view why) {
        logf("[{}] {}", name, why);
        return std::optional<FanParams>{};
    };

    auto get_int = [&](std::string_view key) -> std::optional<int64_t> {
        auto v = t[key].value<int64_t>();
        if (!v)
            logf("[{}] missing or non-integer key '{}'", name, key);
        return v;
    };

    auto target = get_int("target_temp");
    auto offset = get_int("target_temp_offset");
    auto step = get_int("ctrl_step");
    auto count = get_int("power_sample_count");
    auto max_speed = get_int("max_speed");
    if (!target || !offset || !step || !count || !max_speed)
        return std::nullopt;

    auto interval = t["ctrl_interval"].value<double>();
    if (!interval) {
        logf("[{}] missing or non-float key 'ctrl_interval'", name);
        return std::nullopt;
    }

    auto* list = t["min_speed_list"].as_array();
    if (!list || list->empty())
        return fail("'min_speed_list' must be a non-empty array");
    if (list->size() > kMaxMinSpeedEntries)
        return fail(std::format("'min_speed_list' can have at most {} entries",
                                kMaxMinSpeedEntries));

    p.min_speed_list.reserve(list->size());
    for (const auto& node : *list) {
        auto* pair = node.as_array();
        if (!pair || pair->size() != 2)
            return fail("each 'min_speed_list' entry must be a [power, speed] pair");
        auto power = (*pair)[0].value<int64_t>();
        auto speed = (*pair)[1].value<int64_t>();
        if (!power || !speed)
            return fail("'min_speed_list' entries must be integers");
        const auto checked_power = checked_int(*power, 0, kMaxMinSpeedPowerW);
        const auto checked_speed = checked_int(*speed, 0, 100);
        if (!checked_power)
            return fail(std::format("'min_speed_list' power must be within 0-{} W",
                                    kMaxMinSpeedPowerW));
        if (!checked_speed)
            return fail("'min_speed_list' speed values must be within 0-100");
        p.min_speed_list.emplace_back(*checked_power, *checked_speed);
    }

    for (std::size_t i = 1; i < p.min_speed_list.size(); i++) {
        if (p.min_speed_list[i].first <= p.min_speed_list[i - 1].first)
            return fail("'min_speed_list' power values must be strictly ascending");
    }
    const auto target_value = checked_int(*target, 0, 150);
    const auto offset_value = checked_int(*offset, 0, kMaxTargetTempOffset);
    const auto step_value = checked_int(*step, 1, kMaxCtrlStep);
    const auto count_value = checked_int(*count, 1, static_cast<int>(kMaxPowerSamples));
    const auto max_speed_value = checked_int(*max_speed, 0, 100);
    if (!target_value)
        return fail("'target_temp' must be within 0-150 C");
    if (!offset_value)
        return fail(std::format("'target_temp_offset' must be within 0-{} C", kMaxTargetTempOffset));
    if (!step_value)
        return fail(std::format("'ctrl_step' must be within 1-{} percent", kMaxCtrlStep));
    if (!count_value)
        return fail(std::format("'power_sample_count' must be within 1-{}", kMaxPowerSamples));
    if (!max_speed_value)
        return fail("'max_speed' must be within 0-100");
    if (!std::isfinite(*interval) || *interval < kMinIntervalSec || *interval > kMaxIntervalSec)
        return fail(std::format("'ctrl_interval' must be within {}-{} s", kMinIntervalSec,
                                kMaxIntervalSec));

    p.target_temp = *target_value;
    p.temp_offset = *offset_value;
    p.step = *step_value;
    p.max_speed = *max_speed_value;
    p.power_sample_count = *count_value;
    p.interval_ms = static_cast<int>(std::llround(*interval * 1000.0));
    return p;
}

} // namespace

bool update_config_keys(const std::string& path,
                        const std::vector<std::pair<std::string, std::string>>& values) {
    std::ifstream in(path, std::ios::binary);
    if (!in)
        return false;

    std::vector<std::string> lines;
    std::string line;
    while (std::getline(in, line)) {
        if (!line.empty() && line.back() == '\r')
            line.pop_back();
        lines.push_back(line);
    }
    in.close();

    int general = -1;
    for (std::size_t i = 0; i < lines.size(); i++) {
        std::string t = lines[i];
        t.erase(0, t.find_first_not_of(" \t"));
        if (t == "[general]") {
            general = static_cast<int>(i);
            break;
        }
    }
    if (general < 0)
        return false;

    for (const auto& [key, value] : values) {
        const std::string prefix = key + "=";
        const std::string replacement = key + "=\"" + value + "\"";
        bool replaced = false;
        std::size_t insert_at = static_cast<std::size_t>(general) + 1;
        for (std::size_t i = static_cast<std::size_t>(general) + 1; i < lines.size(); i++) {
            std::string t = lines[i];
            t.erase(0, t.find_first_not_of(" \t"));
            if (!t.empty() && t.front() == '[')
                break;
            std::string code = t.substr(0, t.find('#'));
            while (!code.empty() && (code.back() == ' ' || code.back() == '\t'))
                code.pop_back();
            if (code.rfind(prefix, 0) == 0) {
                lines[i] = replacement;
                replaced = true;
                break;
            }
            insert_at = i + 1;
        }
        if (!replaced)
            lines.insert(lines.begin() + static_cast<std::ptrdiff_t>(insert_at), replacement);
    }

    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    if (!out)
        return false;
    for (const auto& l : lines)
        out << l << "\r\n";
    return static_cast<bool>(out);
}

bool update_config_flag(const std::string& path, const std::string& key, bool value) {
    std::ifstream in(path, std::ios::binary);
    if (!in)
        return false;

    std::vector<std::string> lines;
    std::string line;
    while (std::getline(in, line)) {
        if (!line.empty() && line.back() == '\r')
            line.pop_back();
        lines.push_back(line);
    }
    in.close();

    int general = -1;
    for (std::size_t i = 0; i < lines.size(); i++) {
        std::string t = lines[i];
        t.erase(0, t.find_first_not_of(" \t"));
        if (t == "[general]") {
            general = static_cast<int>(i);
            break;
        }
    }
    if (general < 0)
        return false;

    const std::string replacement = key + "=" + (value ? "true" : "false");
    std::vector<std::size_t> matches;
    std::size_t insert_at = static_cast<std::size_t>(general) + 1;
    for (std::size_t i = static_cast<std::size_t>(general) + 1; i < lines.size(); i++) {
        std::string t = lines[i];
        t.erase(0, t.find_first_not_of(" \t"));
        if (!t.empty() && t.front() == '[')
            break;
        std::string code = t.substr(0, t.find('#'));
        const auto eq = code.find('=');
        std::string name = eq == std::string::npos ? code : code.substr(0, eq);
        while (!name.empty() && (name.back() == ' ' || name.back() == '\t'))
            name.pop_back();
        if (name == key)
            matches.push_back(i);
        insert_at = i + 1;
    }
    if (matches.empty()) {
        lines.insert(lines.begin() + static_cast<std::ptrdiff_t>(insert_at), replacement);
    } else {
        lines[matches.front()] = replacement;
        // Duplicate keys are invalid TOML; drop any that an older build left.
        for (std::size_t k = matches.size(); k-- > 1;)
            lines.erase(lines.begin() + static_cast<std::ptrdiff_t>(matches[k]));
    }

    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    if (!out)
        return false;
    for (const auto& l : lines)
        out << l << "\r\n";
    return static_cast<bool>(out);
}

std::optional<Config> load_config(const std::string& path) {
    // First run: no config on disk yet, so materialize the embedded default.
    // Only a missing file triggers this. A file that exists but fails to parse
    // is reported instead of being overwritten, so a broken config a user edited
    // is never silently replaced.
    std::error_code ec;
    if (!std::filesystem::exists(path, ec) && !ec) {
        if (!write_default_config(path)) {
            logf("no config at {} and cannot create it: {}", path, std::strerror(errno));
            return std::nullopt;
        }
        logf("no config at {}, wrote the built-in default", path);
    }

    toml::table root;
    try {
        root = toml::parse_file(path);
    } catch (const toml::parse_error& e) {
        logf("cannot parse {}: {}", path, std::string_view{e.description()});
        return std::nullopt;
    }

    Config cfg;
    bool ok = true;

    auto load_table = [&](std::string_view key, FanParams& out) {
        auto* table = root[key].as_table();
        if (!table) {
            logf("missing table [{}]", key);
            ok = false;
            return;
        }
        auto parsed = parse_fan(*table, key);
        if (parsed)
            out = std::move(*parsed);
        else
            ok = false;
    };

    load_table("cpu", cfg.cpu);
    load_table("gpu", cfg.gpu);
    load_table("gpu_cpu_only", cfg.gpu_cpu_only);

    auto* general = root["general"].as_table();
    if (!general) {
        log("missing table [general]");
        return std::nullopt;
    }

    if (auto lv = (*general)["log_level"].value<std::string>()) {
        if (*lv == "normal")
            cfg.debug_log = false;
        else if (*lv == "debug")
            cfg.debug_log = true;
        else {
            logf("[general] 'log_level' must be \"normal\" or \"debug\", got \"{}\"", *lv);
            ok = false;
        }
    } else {
        log("[general] missing or non-string key 'log_level'");
        ok = false;
    }

    if (auto iv = (*general)["hw_detect_interval"].value<double>()) {
        if (!std::isfinite(*iv) || *iv < kMinDetectIntervalSec || *iv > kMaxIntervalSec) {
            logf("[general] 'hw_detect_interval' must be within {}-{} s", kMinDetectIntervalSec,
                 kMaxIntervalSec);
            ok = false;
        } else {
            cfg.hw_detect_interval_ms = static_cast<int>(std::llround(*iv * 1000.0));
        }
    } else {
        log("[general] missing or non-float key 'hw_detect_interval'");
        ok = false;
    }

    // Optional: which MSR supplies the CPU temperature.
    if (auto src = (*general)["cpu_temp_source"].value<std::string>()) {
        if (*src == "auto" || *src == "package" || *src == "core") {
            cfg.cpu_temp_source = *src;
        } else {
            logf("[general] 'cpu_temp_source' must be \"auto\", \"package\" or \"core\", got \"{}\"",
                 *src);
            ok = false;
        }
    }

    // Optional: which backend controls the fans.
    if (auto b = (*general)["ec_backend"].value<std::string>()) {
        if (*b == "auto" || *b == "wmi" || *b == "pawnio") {
            cfg.ec_backend = *b;
        } else {
            logf("[general] 'ec_backend' must be \"auto\", \"wmi\" or \"pawnio\", got \"{}\"", *b);
            ok = false;
        }
    }

    // Optional: where the CPU temperature comes from.
    if (auto t = (*general)["temp_source"].value<std::string>()) {
        if (*t == "auto" || *t == "pawnio" || *t == "wmi") {
            cfg.temp_source = *t;
        } else {
            logf("[general] 'temp_source' must be \"auto\", \"pawnio\" or \"wmi\", got \"{}\"", *t);
            ok = false;
        }
    }

    // Optional: PCIe power saving switch state, re-applied on startup.
    auto pcie_node = (*general)["pcie_saving"];
    if (auto v = pcie_node.value<bool>(); v && pcie_node.is_boolean())
        cfg.pcie_saving = *v;

    auto* detect = root["gpu_detect"].as_table();
    if (!detect) {
        log("missing table [gpu_detect]");
        return std::nullopt;
    }

    // toml++ converts integers to bool (0/1 and even 2), so inspect the node
    // type instead of trusting value<bool>().
    auto enabled_node = (*detect)["gpu_sleep_detect_enabled"];
    if (auto ev = enabled_node.value<bool>(); ev && enabled_node.is_boolean()) {
        cfg.gpu_detect.enabled = *ev;
    } else {
        log("[gpu_detect] missing or non-boolean key 'gpu_sleep_detect_enabled'");
        ok = false;
    }

    if (auto dv = (*detect)["gpu_sleep_delay"].value<int64_t>()) {
        if (*dv < 1 || *dv > kMaxGpuSleepDelaySec) {
            logf("[gpu_detect] 'gpu_sleep_delay' must be within 1-{} s", kMaxGpuSleepDelaySec);
            ok = false;
        } else {
            cfg.gpu_detect.delay_ms = *dv * 1000;
        }
    } else {
        log("[gpu_detect] missing or non-integer key 'gpu_sleep_delay'");
        ok = false;
    }

    if (auto tv = (*detect)["gpu_sleep_temp"].value<int64_t>()) {
        const auto value = checked_int(*tv, 0, 150);
        if (!value) {
            log("[gpu_detect] 'gpu_sleep_temp' must be within 0-150 C");
            ok = false;
        } else {
            cfg.gpu_detect.sleep_temp = *value;
        }
    } else {
        log("[gpu_detect] missing or non-integer key 'gpu_sleep_temp'");
        ok = false;
    }

    auto* exclude = (*detect)["gpu_proc_exclude"].as_array();
    if (!exclude) {
        log("[gpu_detect] missing or non-array key 'gpu_proc_exclude'");
        ok = false;
    } else {
        cfg.gpu_detect.proc_exclude.reserve(exclude->size());
        for (const auto& node : *exclude) {
            auto s = node.value<std::string>();
            if (!s) {
                log("[gpu_detect] 'gpu_proc_exclude' entries must be strings");
                ok = false;
                break;
            }
            cfg.gpu_detect.proc_exclude.push_back(*s);
        }
    }

    if (!ok)
        return std::nullopt;
    return cfg;
}

} // namespace cfc
