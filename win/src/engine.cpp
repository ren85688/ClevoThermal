#include "engine.hpp"

#include "log.hpp"
#include "platform.hpp"

#include <chrono>
#include <filesystem>
#include <thread>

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

    // curve.toml is the only control law. Missing files are created from the
    // defaults by load_curves(); a broken existing file refuses software fan
    // control so the EC remains in charge instead of running a partial curve.
    const auto curve_path =
        (std::filesystem::path(config_path).parent_path() / "curve.toml").string();
    if (auto c = load_curves(curve_path)) {
        curves_ = std::move(*c);
        log("fan curve loaded (curve-only control)");
    } else {
        if (err)
            *err = "curve.toml 曲线配置无效；未启动软件风扇控制，风扇由 EC 自动控制。详见 cfc.log";
        log("fan curve unusable; refusing software control and leaving fans to EC auto");
        return false;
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
        const bool restored1 = ec_->set_auto(1) == 0;
        const bool restored2 = ec_->set_auto(2) == 0;
        auto_restore_failed_ = !restored1 || !restored2;
        if (!restored1 || !restored2) {
            errorf("failed to restore EC auto control after probe failure (fan1={}, fan2={})",
                   restored1 ? "ok" : "FAILED", restored2 ? "ok" : "FAILED");
        }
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
    auto_restore_failed_ = false;
    logf("control started ({} backend)", backend_);
    return true;
}

bool Engine::update_curves(const Curves& curves, std::string* err, bool rearm_force_cooling) {
    if (!running_ || !control_) {
        if (err)
            *err = "engine is not running";
        return false;
    }
    Curves prepared = curves;
    prepared.cpu.rebuild_cache();
    prepared.gpu.rebuild_cache();
    const Curves previous = curves_;
    // Curve settings do not require reopening sensors, releasing the EC
    // to auto, or rebuilding Control's power histories. Stop the workers,
    // replace the shared Curves object, reset only transient rule latches, then
    // sample immediately. Snapshot temperatures and duties remain visible.
    control_->stop();
    curves_ = std::move(prepared);
    control_->prepare_for_curves_update(previous.fan_assist, rearm_force_cooling);
    control_->start(true);
    log("fan settings updated in place");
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
            bool ok1 = false;
            bool ok2 = false;
            for (int attempt = 1; attempt <= 3 && !(ok1 && ok2); ++attempt) {
                if (!ok1)
                    ok1 = ec_->set_auto(1) == 0;
                if (!ok2)
                    ok2 = ec_->set_auto(2) == 0;
                if (!(ok1 && ok2) && attempt < 3)
                    std::this_thread::sleep_for(std::chrono::milliseconds(100));
            }
            auto_restore_failed_ = !(ok1 && ok2);
            if (auto_restore_failed_)
                errorf("failed to hand both fans back to EC auto after 3 attempts (fan1 {}, fan2 {})",
                       ok1 ? "auto" : "FAILED", ok2 ? "auto" : "FAILED");
            else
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

std::uint64_t Engine::snapshot_sequence() const {
    return control_ ? control_->snapshot_sequence() : 0;
}

} // namespace cfc
