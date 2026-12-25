// Owns the backend objects and the control threads for one configuration.
#pragma once

#include "config.hpp"
#include "control.hpp"
#include "curve.hpp"
#include "ec.hpp"
#include "sensors.hpp"

#include <memory>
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
    bool start(const std::string& config_path, std::string* err);

    // Applies updated curves/policy settings in place. Backends, cached
    // temperature snapshot and current fan duties are preserved; one immediate
    // sample re-evaluates the new settings. Returns false when not running.
    bool update_curves(const Curves& curves, std::string* err, bool rearm_force_cooling = false);

    // Stops the threads and hands both fans back to the EC's own control.
    void stop();

    bool running() const { return running_; }
    // Result of the most recent hand-back to EC auto while stopping a running
    // engine. False means both fans accepted auto (or no stop has run yet).
    bool auto_restore_failed() const { return auto_restore_failed_; }
    Snapshot snapshot() const;
    std::uint64_t snapshot_sequence() const;
    const Config* config() const { return running_ || cfg_loaded_ ? &cfg_ : nullptr; }
    std::string backend() const { return backend_; }
    // "MSR" or "EC": which backend actually supplies the CPU temperature.
    std::string temp_source() const { return temp_source_; }
    // Current in-memory curves. Safe to read from the UI thread after the
    // asynchronous curves update has completed.
    const Curves& curves() const { return curves_; }
    // False when the user hid RPM/duty/power; the sampler then skips those reads.
    bool show_rpm() const { return curves_.show_rpm; }
    bool show_power() const { return curves_.show_power; }

private:
    // Hands both fans back to EC auto, retrying each fan up to 3 times. Updates
    // auto_restore_failed_ and logs the outcome.
    bool hand_back_auto();

    Config cfg_{};
    Curves curves_{};
    bool cfg_loaded_ = false;
    bool running_ = false;
    bool auto_restore_failed_ = false;
    // Kept after stop() so the window can still show what the fans were doing
    // and which backend was in use while it displays the paused state.
    Snapshot last_snap_{};
    std::string backend_;
    std::string temp_source_;
    std::unique_ptr<IEc> ec_;
    std::unique_ptr<ISensors> sensors_;
    std::unique_ptr<Control> control_;
};

} // namespace cfc
