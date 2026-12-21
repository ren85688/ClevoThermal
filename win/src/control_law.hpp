// Pure pieces of the speed law, split out so they can be unit tested without
// threads, an EC or a driver.
#pragma once

#include <algorithm>
#include <array>
#include <cstddef>
#include <utility>
#include <vector>

namespace cfc {

// Upper bound for a power averaging window. At the fastest supported sampling
// interval (0.5 s) this is one minute of history. It also bounds the storage of
// PowerHistory and prevents a malformed config from requesting an oversized
// allocation.
inline constexpr std::size_t kMaxPowerSamples = 120;

// Fixed-capacity ring of the newest power samples. The old vector + erase(begin)
// moved every remaining element after each sample; push() now only advances an
// index and never allocates.
class PowerHistory {
public:
    void push(double value) {
        samples_[head_] = value;
        head_ = (head_ + 1) % samples_.size();
        if (size_ < samples_.size())
            ++size_;
    }

    void clear() {
        head_ = 0;
        size_ = 0;
    }

    std::size_t size() const { return size_; }

    // Average of the newest n samples. n can be smaller than the stored history
    // because CPU power feeds both the CPU fan and the CPU-only GPU fan law.
    double average_tail(std::size_t n) const {
        if (size_ == 0 || n == 0)
            return 0.0;
        const std::size_t take = std::min(n, size_);
        double sum = 0.0;
        for (std::size_t i = 0; i < take; ++i) {
            const std::size_t index = (head_ + samples_.size() - 1 - i) % samples_.size();
            sum += samples_[index];
        }
        return sum / static_cast<double>(take);
    }

private:
    std::array<double, kMaxPowerSamples> samples_{};
    std::size_t head_ = 0; // next slot to overwrite
    std::size_t size_ = 0;
};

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
