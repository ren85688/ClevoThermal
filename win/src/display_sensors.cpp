#include "display_sensors.hpp"

#include "pch.hpp"
#include "power.hpp"

#include <optional>
#include <utility>

namespace cfc {

DisplaySensors::DisplaySensors() {
    worker_ = std::jthread([this](std::stop_token stop) { worker(std::move(stop)); });
}

DisplaySensors::~DisplaySensors() { stop(); }

void DisplaySensors::configure(const Curves& curves) {
    {
        std::lock_guard lock(mu_);
        const bool changed =
            show_pch_ != curves.show_pch || show_disk_ != curves.show_disk ||
            pch_interval_ != std::chrono::milliseconds(curves.pch_refresh_ms) ||
            disk_interval_ != std::chrono::milliseconds(curves.disk_refresh_ms);
        if (!changed)
            return;
        show_pch_ = curves.show_pch;
        show_disk_ = curves.show_disk;
        pch_interval_ = std::chrono::milliseconds(curves.pch_refresh_ms);
        disk_interval_ = std::chrono::milliseconds(curves.disk_refresh_ms);
        const auto now = Clock::now();
        // A newly selected/reloaded configuration refreshes visible values now.
        next_pch_ = now;
        next_disk_ = now;
        next_pcie_ = now;
        ++wake_generation_;
    }
    cv_.notify_all();
}

void DisplaySensors::refresh_now() {
    {
        std::lock_guard lock(mu_);
        const auto now = Clock::now();
        next_pch_ = now;
        next_disk_ = now;
        next_pcie_ = now;
        ++wake_generation_;
    }
    cv_.notify_all();
}

void DisplaySensors::set_visible(bool visible) {
    {
        std::lock_guard lock(mu_);
        if (visible_ == visible)
            return;
        visible_ = visible;
        if (visible) {
            // PCH/disk/PCIe values are not polled while hidden. On re-show make
            // every enabled source due immediately instead of using timestamps
            // from before the window was hidden.
            const auto now = Clock::now();
            next_pch_ = now;
            next_disk_ = now;
            next_pcie_ = now;
        }
        ++wake_generation_;
    }
    cv_.notify_all();
}

DisplaySnapshot DisplaySensors::snapshot() const {
    std::lock_guard lock(mu_);
    return snapshot_;
}

std::uint64_t DisplaySensors::revision() const {
    std::lock_guard lock(mu_);
    return snapshot_.generation;
}

void DisplaySensors::stop() {
    if (!worker_.joinable())
        return;
    worker_.request_stop();
    cv_.notify_all();
    worker_.join();
}

void DisplaySensors::worker(std::stop_token stop) {
    struct Task {
        bool pch = false;
        bool disk = false;
        bool pcie = false;
        unsigned pch_cache_ms = 500;
        unsigned disk_cache_ms = 500;
    };

    for (;;) {
        Task task;
        {
            std::unique_lock lock(mu_);
            for (;;) {
                if (stop.stop_requested())
                    return;
                if (!visible_) {
                    cv_.wait(lock, stop, [&] { return visible_; });
                    continue;
                }

                const auto now = Clock::now();
                std::optional<Clock::time_point> next;
                const auto consider = [&](Clock::time_point due) {
                    if (!next || due < *next)
                        next = due;
                };
                if (show_pch_)
                    consider(next_pch_);
                if (show_disk_)
                    consider(next_disk_);
                consider(next_pcie_);

                if (next && now >= *next)
                    break;

                const auto generation = wake_generation_;
                const auto changed = [&] {
                    return !visible_ || wake_generation_ != generation;
                };
                if (next)
                    cv_.wait_until(lock, stop, *next, changed);
                else
                    cv_.wait(lock, stop, changed);
            }

            const auto now = Clock::now();
            task.pch = show_pch_ && now >= next_pch_;
            task.disk = show_disk_ && now >= next_disk_;
            task.pcie = now >= next_pcie_;
            if (task.pch) {
                next_pch_ = now + pch_interval_;
                task.pch_cache_ms = static_cast<unsigned>(pch_interval_.count());
            }
            if (task.disk) {
                next_disk_ = now + disk_interval_;
                task.disk_cache_ms = static_cast<unsigned>(disk_interval_.count());
            }
            if (task.pcie)
                next_pcie_ = now + std::chrono::milliseconds(2000);
        }

        // Synchronous hardware/system calls happen after releasing mu_, so the
        // UI can still read the previous snapshot or hide/stop without waiting.
        int pch_c = 0;
        bool pch_ok = false;
        std::vector<disk::DiskTemp> disks;
        bool disk_timed_out = false;
        bool pcie_on = false;
        if (task.pch)
            pch_ok = pch::read(&pch_c, nullptr, task.pch_cache_ms);
        if (task.disk && !disk::read_all(&disks, nullptr, task.disk_cache_ms))
            disk_timed_out = disk::unresponsive();
        if (task.pcie)
            pcie_on = power::pcie_saving_active();

        {
            std::lock_guard lock(mu_);
            if (task.pch) {
                snapshot_.pch_ok = pch_ok;
                if (pch_ok)
                    snapshot_.pch_c = pch_c;
            }
            if (task.disk && !disk_timed_out)
                snapshot_.disks = std::move(disks);
            if (task.pcie)
                snapshot_.pcie_on = pcie_on;
            ++snapshot_.generation;
        }
    }
}

} // namespace cfc
