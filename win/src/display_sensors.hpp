// Background polling for display-only hardware data (PCH, disks, PCIe status).
// None of these values participates in fan control, so slow DeviceIoControl or
// PawnIO calls must not block the UI thread.
#pragma once

#include "curve.hpp"
#include "disk.hpp"

#include <chrono>
#include <condition_variable>
#include <mutex>
#include <stop_token>
#include <thread>
#include <vector>

namespace cfc {

struct DisplaySnapshot {
    int pch_c = 0;
    bool pch_ok = false;
    std::vector<disk::DiskTemp> disks;
    bool pcie_on = false;
    std::uint64_t generation = 0; // increments whenever the background worker publishes
};

class DisplaySensors {
public:
    DisplaySensors();
    ~DisplaySensors();
    DisplaySensors(const DisplaySensors&) = delete;
    DisplaySensors& operator=(const DisplaySensors&) = delete;

    // Applies intervals/visibility settings. Safe to call from the UI thread;
    // it only updates state and wakes the worker.
    void configure(const Curves& curves);
    void set_visible(bool visible);
    // Makes every enabled source due immediately (used after sleep/resume so
    // stale values from before the suspend are replaced as soon as possible).
    void refresh_now();
    DisplaySnapshot snapshot() const;
    std::uint64_t revision() const;
    void stop();

private:
    using Clock = std::chrono::steady_clock;

    void worker(std::stop_token stop);

    mutable std::mutex mu_;
    std::condition_variable_any cv_;
    bool visible_ = false;
    bool show_pch_ = true;
    bool show_disk_ = true;
    std::chrono::milliseconds pch_interval_{2000};
    std::chrono::milliseconds disk_interval_{5000};
    Clock::time_point next_pch_{};
    Clock::time_point next_disk_{};
    Clock::time_point next_pcie_{};
    std::uint64_t wake_generation_ = 0;
    DisplaySnapshot snapshot_;
    std::jthread worker_;
};

} // namespace cfc
