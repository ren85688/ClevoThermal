// Pure scheduling policy for disk enumeration (no Windows API, unit-testable).
#pragma once

#include <cstdint>

namespace cfc::disk {

// An empty result is retried only this often. A machine whose drives cannot
// report temperature must not rescan PhysicalDrive0..15 on every UI refresh.
inline constexpr std::uint64_t kEmptyRetryMs = 30'000;
// Known devices are sampled individually; their topology/model cache is only
// refreshed at this low frequency to pick up hot-plug changes.
inline constexpr std::uint64_t kDeviceRefreshMs = 300'000;

class EnumerationPolicy {
public:
    // True when another PhysicalDrive0..15 discovery pass is due.
    bool due(std::uint64_t now_ms, bool have_devices) const {
        if (!attempted_ || force_ || now_ms < attempted_at_ms_)
            return true;
        const std::uint64_t interval = have_devices ? kDeviceRefreshMs : kEmptyRetryMs;
        return now_ms - attempted_at_ms_ >= interval;
    }

    // Record every attempt, including an attempt that discovered no devices.
    void note_attempt(std::uint64_t now_ms) {
        attempted_ = true;
        attempted_at_ms_ = now_ms;
        force_ = false;
    }

    // Known devices all failed a temperature read. Ask for an early discovery
    // pass on the next scheduler decision, but note_attempt() still prevents
    // that from turning into a per-sample enumeration loop when the rescan
    // finds no temperature-capable device.
    void note_all_samples_failed() { force_ = true; }

    // Forget all past attempts (sleep/resume, manual refresh): the next due()
    // returns true regardless of the previous interval.
    void reset() {
        attempted_ = false;
        force_ = false;
        attempted_at_ms_ = 0;
    }

private:
    bool attempted_ = false;
    bool force_ = false;
    std::uint64_t attempted_at_ms_ = 0;
};

} // namespace cfc::disk
