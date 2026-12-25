#include "config.hpp"

#include "config_util.hpp"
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

std::optional<FanLimits> parse_limits(const toml::table& t, std::string_view name) {
    auto max_speed = t["max_speed"].value<int64_t>();
    if (!max_speed) {
        logf("[{}] missing or non-integer key 'max_speed'", name);
        return std::nullopt;
    }
    const auto checked = checked_int(*max_speed, 0, 100);
    if (!checked) {
        logf("[{}] 'max_speed' must be within 0-100", name);
        return std::nullopt;
    }
    FanLimits limits;
    limits.max_speed = *checked;
    return limits;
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
        const std::string replacement = key + "=\"" + value + "\"";
        std::vector<std::size_t> matches;
        std::size_t insert_at = static_cast<std::size_t>(general) + 1;
        for (std::size_t i = static_cast<std::size_t>(general) + 1; i < lines.size(); i++) {
            std::string t = lines[i];
            t.erase(0, t.find_first_not_of(" \t"));
            if (!t.empty() && t.front() == '[')
                break;
            std::string code = t.substr(0, t.find('#')); // comment stripped
            // Match on the key name so hand-edited forms such as `key = "x"` are
            // replaced instead of silently gaining a duplicate (invalid TOML) key.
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

    auto load_table = [&](std::string_view key, FanLimits& out) {
        auto* table = root[key].as_table();
        if (!table) {
            logf("missing table [{}]", key);
            ok = false;
            return;
        }
        auto parsed = parse_limits(*table, key);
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
