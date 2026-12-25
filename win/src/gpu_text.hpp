// Pure text parsing for nvidia-smi output, split out of sensors_win.cpp so the
// strict numeric validation (rejecting "N/A", "[Not Supported]", trailing junk,
// out-of-range and non-finite values) is covered by unit tests without needing
// the Windows sensor backend.
#pragma once

#include "sensors.hpp"

#include <cerrno>
#include <cmath>
#include <cstdlib>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace cfc {
namespace gpu_text_detail {

inline std::string_view trim_view(std::string_view s) {
    while (!s.empty() && (s.front() == ' ' || s.front() == '\t' || s.front() == '\r' ||
                          s.front() == '\n'))
        s.remove_prefix(1);
    while (!s.empty() && (s.back() == ' ' || s.back() == '\t' || s.back() == '\r' ||
                          s.back() == '\n'))
        s.remove_suffix(1);
    return s;
}

inline std::string trim(const std::string& s) {
    const std::string_view v = trim_view(s);
    return std::string(v);
}

// Strict base-10 integer in [lo, hi]: no leading '[', no trailing characters.
inline bool parse_int(std::string_view s, long lo, long hi, long* value) {
    if (s.empty() || s.front() == '[')
        return false;
    const std::string copy(s);
    char* end = nullptr;
    errno = 0;
    const long v = std::strtol(copy.c_str(), &end, 10);
    if (errno != 0 || end != copy.c_str() + copy.size() || v < lo || v > hi)
        return false;
    *value = v;
    return true;
}

} // namespace gpu_text_detail

// Parses one `nvidia-smi --query-gpu=temperature.gpu,power.draw,utilization.gpu
// --format=csv,noheader,nounits` output (possibly several GPU lines; only the
// first is used). Returns false when no valid temperature is present.
inline bool parse_smi_meter_text(const std::string& text, GpuMeter* out) {
    using namespace gpu_text_detail;
    if (trim_view(text).empty())
        return false;
    const auto line_end = text.find('\n');
    const std::string line = trim(text.substr(0, line_end));

    int field = 0;
    std::optional<int> temp;
    double power = 0.0;
    int util = 0;
    bool util_valid = false;
    std::size_t pos = 0;
    while (pos <= line.size()) {
        const auto comma = line.find(',', pos);
        const std::string part =
            trim(line.substr(pos, comma == std::string::npos ? std::string::npos : comma - pos));
        if (field == 0) {
            long v = 0;
            if (parse_int(part, 0, 150, &v))
                temp = static_cast<int>(v);
        } else if (field == 1) {
            // Power can read "[N/A]" on a suspended laptop GPU. That is not a
            // failed query: the temperature is the value the control law needs,
            // so an unavailable wattage is treated as zero.
            char* end = nullptr;
            errno = 0;
            const double v = std::strtod(part.c_str(), &end);
            if (!part.empty() && part[0] != '[' && errno == 0 &&
                end == part.c_str() + part.size() && std::isfinite(v) && v >= 0.0 &&
                v < 100000.0)
                power = v;
        } else if (field == 2) {
            long v = 0;
            if (parse_int(part, 0, 100, &v)) {
                util = static_cast<int>(v);
                util_valid = true;
            }
        }
        field++;
        if (comma == std::string::npos)
            break;
        pos = comma + 1;
    }

    if (!temp || field < 2)
        return false;
    if (out) {
        out->temp_c = *temp;
        out->power_w = power;
        out->util_pct = util < 0 ? 0 : (util > 100 ? 100 : util);
        out->util_valid = util_valid;
    }
    return true;
}

// Parses `nvidia-smi --query-compute-apps=pid,process_name --format=csv,noheader`.
// "1234, C:\path\app.exe": the name is everything after the first comma.
inline void parse_smi_compute_apps(const std::string& text, GpuProcList* out) {
    using namespace gpu_text_detail;
    if (!out)
        return;
    out->names.clear();
    out->unidentified = false;
    std::size_t pos = 0;
    while (pos < text.size()) {
        const auto nl = text.find('\n', pos);
        const std::string line =
            trim(text.substr(pos, nl == std::string::npos ? std::string::npos : nl - pos));
        pos = nl == std::string::npos ? text.size() : nl + 1;
        if (line.empty())
            continue;
        const auto comma = line.find(',');
        const std::string name = comma == std::string::npos ? line : trim(line.substr(comma + 1));
        if (name.empty())
            out->unidentified = true;
        else
            out->names.push_back(name);
    }
}

// True when at least one reported client does not match any exclude pattern.
inline bool gpu_clients_in_use(const std::vector<std::string>& names,
                               const std::vector<std::string>& exclude) {
    for (const auto& name : names) {
        bool excluded = false;
        for (const auto& pat : exclude) {
            if (!pat.empty() && name.find(pat) != std::string::npos) {
                excluded = true;
                break;
            }
        }
        if (!excluded)
            return true;
    }
    return false;
}

} // namespace cfc