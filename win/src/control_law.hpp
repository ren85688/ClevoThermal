// Pure control-math helpers, split out so they can be unit tested without
// threads, an EC or a driver.
#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>

namespace cfc {

// Power is display-only now: the simplified curve engine and both fans' power
// readouts use the newest five samples. Keeping the ring capacity equal to the
// display window avoids carrying 120 stale slots per history.
inline constexpr std::size_t kMaxPowerSamples = 5;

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

    // Average of the newest n samples (used by the optional power readout).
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

// Fractional percent carried between slew ticks. The previous integer-only
// helper rounded every sub-1 % step up to a full 1 % per call: at the default
// 200 ms tick a 1 %/s ramp actually moved 5 %/s (and 2 %/s moved 10 %/s). The
// remainder now carries over so low rates are honoured accurately.
struct SlewState {
    double carry = 0.0;          // signed fractional percent not yet spent
    int pending_step = 0;        // percent deducted by the last slew_step() call

    void reset() {
        carry = 0.0;
        pending_step = 0;
    }

    // Puts the last deducted step back when the EC rejected/skipped the write,
    // so the movement is retried on a later tick instead of being lost.
    void refund() {
        carry += static_cast<double>(pending_step);
        pending_step = 0;
    }

    void commit() { pending_step = 0; }
};

// Moves current toward target by at most the configured rate over dt seconds,
// carrying the fractional remainder in `state` across ticks. No minimum step is
// forced: with a 200 ms tick, 1 %/s moves 1 % every 5 ticks instead of 1 % per
// tick. Returns current unchanged while less than one whole percent has accrued.
inline int slew_step(int current, int target, int up_rate, int down_rate, double dt_s,
                     SlewState& state) {
    const double dt = std::clamp(dt_s, 0.0, 10.0);
    state.pending_step = 0;
    if (target == current) {
        state.carry = 0.0;
        return current;
    }
    const bool up = target > current;
    const double rate = up ? up_rate : down_rate;
    // A direction change discards credit accumulated for the opposite direction.
    if ((state.carry > 0.0 && !up) || (state.carry < 0.0 && up))
        state.carry = 0.0;
    state.carry += (up ? 1.0 : -1.0) * rate * dt;
    const int step = static_cast<int>(std::floor(std::abs(state.carry) + 1e-9));
    if (step < 1)
        return current;
    const int distance = std::abs(target - current);
    if (step >= distance) {
        state.carry = 0.0;
        state.pending_step = up ? distance : -distance;
        return target;
    }
    state.pending_step = up ? step : -step;
    state.carry -= static_cast<double>(state.pending_step);
    return current + state.pending_step;
}

} // namespace cfc
