#include "engine.hpp"

#include "log.hpp"
#include "platform.hpp"

#include <filesystem>

namespace cfc {

Engine::~Engine() { stop(); }

bool Engine::start(const std::string& config_path, std::string* err) {
    // Keep the last UI-visible temperatures and applied duties across both a
    // full reload and pause/resume. They are displayed immediately after the
    // new Control starts and seed the fan threads so they do not jump to 20%.
    const bool had_control = control_ != nullptr;
    const Snapshot previous = control_ ? control_->snapshot() : last_snap_;
    const bool have_cache = had_control || previous.fans[0].speed > 0 ||
                            previous.fans[1].speed > 0 || previous.fans[0].temp > 0 ||
                            previous.fans[1].temp > 0;
    stop();

    auto loaded = load_config(config_path);
    if (!loaded) {
        if (err)
            *err = "config.toml 配置无效（详见 cfc.log）";
        return false;
    }
    cfg_ = std::move(*loaded);
    cfg_loaded_ = true;

    // The curve is optional and lives next to config.toml. A broken curve file
    // disables curve mode instead of refusing to start: the original control law
    // is still a safe fallback.
    const auto curve_path =
        (std::filesystem::path(config_path).parent_path() / "curve.toml").string();
    if (auto c = load_curves(curve_path)) {
        curves_ = std::move(*c);
        curve_mode_ = curves_.enabled;
        logf("fan curve loaded ({} mode)", curve_mode_ ? "curve" : "config law");
    } else {
        curves_ = default_curves();
        curves_.enabled = false;
        curve_mode_ = false;
        log("fan curve unusable; falling back to the config.toml control law");
    }

    set_level(cfg_.debug_log ? Level::Debug : Level::Norm);

    backend_.clear();
    temp_source_.clear();
    ec_ = simulation_mode() ? make_sim_ec() : make_real_ec(cfg_.ec_backend);
    std::string why;
    if (!ec_->init(&why)) {
        if (err)
            *err = why;
        // A failed init must not leave a half-initialised backend owned by the
        // engine until the next reload or process exit.
        ec_.reset();
        return false;
    }

    sensors_ = simulation_mode()
                   ? make_sim_sensors()
                   : make_real_sensors(cfg_.cpu_temp_source, cfg_.temp_source);
    control_ = std::make_unique<Control>(cfg_, *ec_, *sensors_, &curves_);
    if (!control_->probe(&why)) {
        if (err)
            *err = why;
        control_.reset();
        ec_->set_auto(1);
        ec_->set_auto(2);
        ec_.reset();
        sensors_.reset();
        return false;
    }

    if (have_cache) {
        control_->seed_snapshot(previous);
        control_->start(true);
    } else {
        control_->start();
    }
    backend_ = ec_->backend();
    temp_source_ = sensors_->temp_source_name();
    running_ = true;
    logf("control started ({} backend)", backend_);
    return true;
}

bool Engine::update_curves(const Curves& curves, std::string* err, bool rearm_force_cooling) {
    if (!running_ || !control_) {
        if (err)
            *err = "engine is not running";
        return false;
    }
    // Switching from curve mode to the original power law needs a working CPU
    // package-energy counter. Validate before stopping the old workers so a
    // driverless temperature backend cannot accidentally enter config-law mode.
    if (!control_->validate_mode(curves.enabled, err))
        return false;
    const Curves previous = curves_;
    // Curve-only settings do not require reopening sensors, releasing the EC
    // to auto, or rebuilding Control's power histories. Stop the workers,
    // replace the shared Curves object, reset only transient rule latches, then
    // sample immediately. Snapshot temperatures and duties remain visible.
    control_->stop();
    curves_ = curves;
    curve_mode_ = curves_.enabled;
    control_->prepare_for_curves_update(previous.fan_assist, rearm_force_cooling);
    control_->start(true);
    logf("fan settings updated in place ({} mode)", curve_mode_ ? "curve" : "config law");
    return true;
}

void Engine::stop() {
    if (control_) {
        last_snap_ = control_->snapshot();
        control_->stop();
        control_.reset();
    }
    if (ec_) {
        // Only a backend that completed init/start may be handed back to auto.
        // Calling set_auto on a half-initialised PawnIO backend would dereference
        // a null execute entry point.
        if (running_) {
            ec_->set_auto(1);
            ec_->set_auto(2);
            log("fans restored to EC auto");
        }
        ec_.reset();
    }
    sensors_.reset();
    running_ = false;
}

Snapshot Engine::snapshot() const {
    if (control_)
        return control_->snapshot();
    return last_snap_;
}

} // namespace cfc
