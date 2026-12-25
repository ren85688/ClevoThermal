#include "config.hpp"

#include "config_util.hpp"
#include "log.hpp"
#include "platform.hpp"

#include <toml.hpp>

#include <cerrno>
#include <cmath>
#include <cstdint>
#include <cstring>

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
    return write_file_utf8(path, std::string_view(reinterpret_cast<const char*>(kDefaultConfig),
                                                   sizeof(kDefaultConfig)));
}

// All config file IO goes through the UTF-8 helpers (wide Win32 APIs) so
// non-ASCII profile paths and long paths work; edits are written to a temp file
// and atomically replace the original so a crash cannot truncate config.toml.
bool read_lines_utf8(const std::string& path, std::vector<std::string>* lines) {
    std::string text;
    if (!read_file_utf8(path, &text))
        return false;
    lines->clear();
    std::size_t pos = 0;
    while (pos < text.size()) {
        const std::size_t nl = text.find('\n', pos);
        std::string line = text.substr(pos, nl == std::string::npos ? std::string::npos : nl - pos);
        if (!line.empty() && line.back() == '\r')
            line.pop_back();
        lines->push_back(std::move(line));
        if (nl == std::string::npos)
            break;
        pos = nl + 1;
    }
    return true;
}

bool write_lines_utf8(const std::string& path, const std::vector<std::string>& lines) {
    std::string data;
    for (const auto& l : lines) {
        data += l;
        data += "\r\n";
    }
    const std::string tmp = path + ".tmp";
    if (!write_file_utf8(tmp, data))
        return false;
    if (!move_file_replace_utf8(tmp, path)) {
        remove_file_utf8(tmp);
        return false;
    }
    return true;
}

// Index of the first '#' that is outside quotes, or npos. Tracks both basic
// ("...") and literal ('...') strings so a '#' inside a value is not mistaken
// for a comment.
std::size_t toml_comment_pos(std::string_view line) {
    bool in_double = false;
    bool in_single = false;
    for (std::size_t i = 0; i < line.size(); ++i) {
        const char ch = line[i];
        if (in_double) {
            if (ch == '\\' && i + 1 < line.size()) {
                ++i;
                continue;
            }
            if (ch == '"')
                in_double = false;
        } else if (in_single) {
            if (ch == '\'')
                in_single = false;
        } else if (ch == '"') {
            in_double = true;
        } else if (ch == '\'') {
            in_single = true;
        } else if (ch == '#') {
            return i;
        }
    }
    return std::string_view::npos;
}

std::string_view strip_toml_comment(std::string_view line) {
    const std::size_t pos = toml_comment_pos(line);
    return pos == std::string_view::npos ? line : line.substr(0, pos);
}

std::string_view trim_ws(std::string_view s) {
    while (!s.empty() && (s.front() == ' ' || s.front() == '\t' || s.front() == '\r'))
        s.remove_prefix(1);
    while (!s.empty() && (s.back() == ' ' || s.back() == '\t' || s.back() == '\r'))
        s.remove_suffix(1);
    return s;
}

// Replaces `key=...` entries inside [general] with the given raw replacement,
// appending when absent and collapsing duplicates (invalid TOML).
bool update_general_entries(const std::string& path,
                            const std::vector<std::pair<std::string, std::string>>& entries) {
    std::vector<std::string> lines;
    if (!read_lines_utf8(path, &lines))
        return false;

    int general = -1;
    for (std::size_t i = 0; i < lines.size(); i++) {
        // Same normalization as keys: strip an unquoted trailing comment and
        // trim whitespace on BOTH sides, so `[general] # note` and `[general]  `
        // are recognized like toml++ recognizes them.
        if (trim_ws(strip_toml_comment(lines[i])) == "[general]") {
            general = static_cast<int>(i);
            break;
        }
    }
    if (general < 0)
        return false;

    for (const auto& [key, replacement] : entries) {
        std::vector<std::size_t> matches;
        std::size_t insert_at = static_cast<std::size_t>(general) + 1;
        for (std::size_t i = static_cast<std::size_t>(general) + 1; i < lines.size(); i++) {
            const std::string_view code = strip_toml_comment(lines[i]);
            const std::string_view trimmed = trim_ws(code);
            if (!trimmed.empty() && trimmed.front() == '[')
                break;
            // Match on the key name so hand-edited forms such as `key = "x"` are
            // replaced instead of silently gaining a duplicate (invalid TOML) key.
            const auto eq = code.find('=');
            const std::string_view name = eq == std::string_view::npos ? code : code.substr(0, eq);
            if (trim_ws(name) == key)
                matches.push_back(i);
            insert_at = i + 1;
        }
        if (matches.empty()) {
            lines.insert(lines.begin() + static_cast<std::ptrdiff_t>(insert_at), replacement);
        } else {
            // Keep the user's trailing comment on the replaced line.
            const std::string& old = lines[matches.front()];
            const std::size_t hash = toml_comment_pos(old);
            lines[matches.front()] =
                hash == std::string::npos ? replacement : replacement + "  " + old.substr(hash);
            // Duplicate keys are invalid TOML; drop any that an older build left.
            for (std::size_t k = matches.size(); k-- > 1;)
                lines.erase(lines.begin() + static_cast<std::ptrdiff_t>(matches[k]));
        }
    }
    return write_lines_utf8(path, lines);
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
    std::vector<std::pair<std::string, std::string>> entries;
    entries.reserve(values.size());
    for (const auto& [key, value] : values)
        entries.emplace_back(key, key + "=\"" + value + "\"");
    return update_general_entries(path, entries);
}

bool update_config_flag(const std::string& path, const std::string& key, bool value) {
    return update_general_entries(path, {{key, key + "=" + (value ? "true" : "false")}});
}

std::optional<Config> load_config(const std::string& path) {
    // First run: no config on disk yet, so materialize the embedded default.
    // Only a missing file triggers this. A file that exists but fails to parse
    // is reported instead of being overwritten, so a broken config a user edited
    // is never silently replaced.
    if (!file_exists_utf8(path)) {
        if (!write_default_config(path)) {
            logf("no config at {} and cannot create it", path);
            return std::nullopt;
        }
        logf("no config at {}, wrote the built-in default", path);
    }

    std::string text;
    if (!read_file_utf8(path, &text)) {
        logf("cannot read {}", path);
        return std::nullopt;
    }

    toml::table root;
    try {
        root = toml::parse(text, path);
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
