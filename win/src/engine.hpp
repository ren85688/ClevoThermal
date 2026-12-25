// Owns the backend objects and the control threads for one configuration.
#pragma once

#include "config.hpp"
#include "control.hpp"
#include "curve.hpp"
#include "ec.hpp"
#include "sensors.hpp"

#include <atomic>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>

namespace cfc {

class Engine {
public:
    Engine() = default;
    ~Engine();

    Engine(const Engine&) = delete;
    Engine& operator=(const Engine&) = delete;

    // Loads config.toml, brings up the driver and sensors, then starts the three
    // control threads. On failure *err explains why and nothing is left running.
    // May be called from a background thread: start/stop/update_curves are
    // serialized internally and the read-only accessors below are thread-safe.
    bool start(const std::string& config_path, std::string* err);

    // Applies updated curves/policy settings in place. Backends, cached
    // temperature snapshot and current fan duties are preserved; one immediate
    // sample re-evaluates the new settings. Returns false when not running or
    // when the supplied curves fail range validation.
    bool update_curves(const Curves& curves, std::string* err, bool rearm_force_cooling = false);

    // Stops the threads and hands both fans back to the EC's own control.
    void stop();

    bool running() const { return running_.load(std::memory_order_acquire); }
    // Result of the most recent hand-back to EC auto while stopping a running
    // engine. False means both fans accepted auto (or no stop has run yet).
    bool auto_restore_failed() const {
        return auto_restore_failed_.load(std::memory_order_acquire);
    }
    // True when the backend accepted the auto request but a readback could not
    // confirm it took effect (WMI with an unchanged duty readback). The fans may
    // still be in the EC's manual mode, so callers must not report success.
    bool auto_restore_unconfirmed() const {
        return auto_restore_unconfirmed_.load(std::memory_order_acquire);
    }
    Snapshot snapshot() const;
    std::uint64_t snapshot_sequence() const;
    const Config* config() const;
    std::string backend() const;
    // "MSR" or "EC": which backend actually supplies the CPU temperature.
    std::string temp_source() const;
    // Current in-memory curves (copy taken under the state lock, so it is safe
    // to read from the UI thread while a hot update runs on the worker thread).
    Curves curves() const;
    // False when the user hid RPM/duty/power; the sampler then skips those reads.
    bool show_rpm() const;
    bool show_power() const;

private:
    enum class HandBack { Confirmed, Unconfirmed, Failed };
    // Hands both fans back to EC auto, retrying each fan up to 3 times. Updates
    // auto_restore_failed_/auto_restore_unconfirmed_ and logs the outcome.
    HandBack hand_back_auto(IEc& ec);
    // stop() without taking op_mu_ (called from start() and stop()).
    void stop_locked();

    mutable std::mutex op_mu_;    // serializes start / stop / update_curves
    mutable std::mutex state_mu_; // guards the short-lived fields below
    Config cfg_{};
    Curves curves_{};
    bool cfg_loaded_ = false;
    std::atomic<bool> running_{false};
    std::atomic<bool> auto_restore_failed_{false};
    std::atomic<bool> auto_restore_unconfirmed_{false};
    // Kept after stop() so the window can still show what the fans were doing
    // and which backend was in use while it displays the paused state.
    Snapshot last_snap_{};
    std::string backend_;
    std::string temp_source_;
    std::shared_ptr<IEc> ec_;
    std::shared_ptr<ISensors> sensors_;
    std::shared_ptr<Control> control_;
};

} // namespace cfc