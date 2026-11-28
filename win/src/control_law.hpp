// Pure pieces of the speed law, split out so they can be unit tested without
// threads, an EC or a driver.
#pragma once

#include <algorithm>
#include <cstddef>
#include <numeric>
#include <utility>
#include <vector>

namespace cfc {

// Step lookup from min_speed_list: the average power selects a row, whose speed
// becomes the floor. Below the first row the first speed applies, above the last
// row the last speed applies.
inline int lookup_min_speed(const std::vector<std::pair<int, int>>& list, double avg_power) {
    int speed = list.front().second;
    for (const auto& [power, s] : list) {
        if (avg_power >= power)
            speed = s;
        else
            break;
    }
    return speed;
}

// Average of the newest n samples. The history may be longer than one fan needs,
// because a single source can feed two fans with different window sizes.
inline double average_tail(const std::vector<double>& v, std::size_t n) {
    if (v.empty() || n == 0)
        return 0.0;
    const std::size_t take = std::min(n, v.size());
    const auto first = v.end() - static_cast<std::ptrdiff_t>(take);
    return std::accumulate(first, v.end(), 0.0) / static_cast<double>(take);
}

inline void push_window(std::vector<double>& v, double value, std::size_t cap) {
    v.push_back(value);
    if (v.size() > cap)
        v.erase(v.begin());
}

// Moves current toward target by at most the configured rate over dt seconds.
// Used by curve mode instead of config.toml ctrl_step, whose 2-5 %/s is tuned for
// the original temperature-band law and made a large curve jump take half a
// minute. At least 1 % per call so a very short dt cannot stall the fan.
inline int slew_step(int current, int target, int up_rate, int down_rate, double dt_s) {
    const double dt = std::clamp(dt_s, 0.0, 10.0);
    if (target > current) {
        const int step = std::max(1, static_cast<int>(up_rate * dt + 0.5));
        return std::min(target, current + step);
    }
    if (target < current) {
        const int step = std::max(1, static_cast<int>(down_rate * dt + 0.5));
        return std::max(target, current - step);
    }
    return current;
}

} // namespace cfc
