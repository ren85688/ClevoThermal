// Persisted backup of the PCIe "Link State Power Management" indexes that
// set_pcie_saving(true) overwrites. Kept as a tiny TOML-like text file beside
// the user config so the originals survive a restart/crash while saving is on.
#pragma once

#include <cstdint>
#include <format>
#include <string>
#include <string_view>
#include <vector>

namespace cfc {

struct PowerBackupEntry {
    std::string scheme; // "xxxxxxxx-xxxx-xxxx-xxxx-xxxxxxxxxxxx" (no braces)
    std::uint32_t ac = 0;
    std::uint32_t dc = 0;
};

inline std::string format_power_backup(const std::vector<PowerBackupEntry>& entries) {
    std::string out = "# ClevoFanControl PCIe ASPM backup: original power-plan indexes\n";
    for (const auto& e : entries) {
        out += "[[plan]]\n";
        out += std::format("scheme = \"{}\"\n", e.scheme);
        out += std::format("ac = {}\n", e.ac);
        out += std::format("dc = {}\n", e.dc);
    }
    return out;
}

namespace power_backup_detail {

inline std::string_view trim(std::string_view s) {
    while (!s.empty() && (s.front() == ' ' || s.front() == '\t' || s.front() == '\r'))
        s.remove_prefix(1);
    while (!s.empty() && (s.back() == ' ' || s.back() == '\t' || s.back() == '\r'))
        s.remove_suffix(1);
    return s;
}

inline bool parse_u32(std::string_view text, std::uint32_t* out) {
    text = trim(text);
    if (text.empty())
        return false;
    std::uint64_t value = 0;
    for (const char ch : text) {
        if (ch < '0' || ch > '9')
            return false;
        value = value * 10 + static_cast<unsigned>(ch - '0');
        if (value > 0xFFFFFFFFull)
            return false;
    }
    if (out)
        *out = static_cast<std::uint32_t>(value);
    return true;
}

inline bool valid_scheme_text(std::string_view s) {
    if (s.empty() || s.size() > 64)
        return false;
    for (const char ch : s) {
        const bool hex = (ch >= '0' && ch <= '9') || (ch >= 'a' && ch <= 'f') || (ch >= 'A' && ch <= 'F');
        if (!hex && ch != '-' && ch != '{' && ch != '}')
            return false;
    }
    return true;
}

} // namespace power_backup_detail

// Parses the backup file. Incomplete or malformed entries are dropped instead of
// guessed; returns false only when the text is malformed beyond recovery (in
// which case *out keeps whatever complete entries were parsed).
inline bool parse_power_backup(std::string_view text, std::vector<PowerBackupEntry>* out) {
    using namespace power_backup_detail;
    std::vector<PowerBackupEntry> entries;
    bool in_entry = false;
    bool have_scheme = false;
    bool have_ac = false;
    bool have_dc = false;
    PowerBackupEntry cur;
    bool clean = true;

    const auto flush = [&] {
        if (!in_entry)
            return;
        if (have_scheme && have_ac && have_dc)
            entries.push_back(cur);
        else
            clean = false;
        in_entry = false;
        have_scheme = have_ac = have_dc = false;
        cur = {};
    };

    size_t pos = 0;
    while (pos <= text.size()) {
        const size_t nl = text.find('\n', pos);
        const std::string_view line =
            trim(text.substr(pos, nl == std::string_view::npos ? std::string_view::npos : nl - pos));
        if (line == "[[plan]]") {
            flush();
            in_entry = true;
            have_scheme = have_ac = have_dc = false;
            cur = {};
        } else if (!line.empty() && line.front() != '#') {
            const size_t eq = line.find('=');
            if (eq == std::string_view::npos) {
                clean = false;
            } else if (!in_entry) {
                clean = false;
            } else {
                const std::string_view key = trim(line.substr(0, eq));
                std::string_view value = trim(line.substr(eq + 1));
                // Tolerate trailing '# ...' comments after a value (values are
                // numbers or GUIDs, neither of which can contain '#').
                if (const size_t hash = value.find('#'); hash != std::string_view::npos)
                    value = trim(value.substr(0, hash));
                if (key == "scheme") {
                    if (value.size() >= 2 && value.front() == '"' && value.back() == '"') {
                        value.remove_prefix(1);
                        value.remove_suffix(1);
                    }
                    if (have_scheme || !valid_scheme_text(value)) {
                        clean = false;
                    } else {
                        cur.scheme = std::string(value);
                        have_scheme = true;
                    }
                } else if (key == "ac") {
                    if (have_ac || !parse_u32(value, &cur.ac))
                        clean = false;
                    else
                        have_ac = true;
                } else if (key == "dc") {
                    if (have_dc || !parse_u32(value, &cur.dc))
                        clean = false;
                    else
                        have_dc = true;
                } else {
                    clean = false;
                }
            }
        }
        if (nl == std::string_view::npos)
            break;
        pos = nl + 1;
    }
    flush();
    if (out)
        *out = std::move(entries);
    return clean;
}

} // namespace cfc