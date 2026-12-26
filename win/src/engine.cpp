#include "engine.hpp"

#include "log.hpp"
#include "platform.hpp"

#include <chrono>
#include <thread>
#include <utility>

namespace cfc {

namespace {

std::mutex g_factory_mu;
EcFactory g_ec_factory;
SensorsFactory g_sensors_factory;

} // namespace

Engine::~Engine() { stop(); }

void set_backend_factories(EcFactory ec_factory, SensorsFactory sensors_factory) {
    std::lock_guard lock(g_factory_mu);
    g_ec_factory = std::move(ec_factory);
    g_sensors_factory = std::move(sensors_factory);
}

bool Engine::start(const std::string& config_path, std::string* err) {
    std::lock_guard op_lock(op_mu_);

    // Keep the last UI-visible temperatures and applied duties across both a
    // full reload and pause/resume. They are displayed immediately after the
    // new Control starts and seed the fan threads so they do not jump to 20%.
    Snapshot previous;
    bool had_control = false;
    {
        std::shared_ptr<Control> ctrl;
        {
            std::lock_guard lock(state_mu_);
            had_control = control_ != nullptr;
            ctrl = control_;
            if (!ctrl)
                previous = last_snap_;
        }
        if (ctrl)
            previous = ctrl->snapshot();
    }
    const bool have_cache = had_control || previous.fans[0].speed > 0 ||
                            previous.fans[1].speed > 0 || previous.fans[0].temp > 0 ||
                            previous.fans[1].temp > 0;
    stop_locked();

    auto loaded = load_config(config_path);
    if (!loaded) {
        if (err)
            *err = "config.toml 配置无效（详见 cfc.log）";
        return false;
    }
    const bool debug_log = loaded->debug_log;
    const std::string ec_backend = loaded->ec_backend;
    const std::string cpu_temp_source = loaded->cpu_temp_source;
    const std::string temp_source = loaded->temp_source;

    // curve.toml is the only control law. Missing files are created from the
    // defaults by load_curves(); a broken existing file refuses software fan
    // control so the EC remains in charge instead of running a partial curve.
    const std::string curve_path = path_sibling_utf8(config_path, "curve.toml");
    std::string migration_warning;
    auto loaded_curves = load_curves(curve_path, &migration_warning);
    if (!loaded_curves) {
        if (err)
            *err = "curve.toml 曲线配置无效；未启动软件风扇控制，风扇由 EC 自动控制。详见 cfc.log";
        log("fan curve unusable; refusing software control and leaving fans to EC auto");
        return false;
    }
    {
        std::lock_guard lock(state_mu_);
        cfg_ = std::move(*loaded);
        cfg_loaded_ = true;
        curves_ = std::move(*loaded_curves);
        curve_warning_ = std::move(migration_warning);
    }
    log("fan curve loaded (curve-only control)");

    set_level(debug_log ? Level::Debug : Level::Norm);

    {
        std::lock_guard lock(state_mu_);
        backend_.clear();
        temp_source_.clear();
    }
    EcFactory ec_factory;
    SensorsFactory sensors_factory;
    {
        std::lock_guard lock(g_factory_mu);
        ec_factory = g_ec_factory;
        sensors_factory = g_sensors_factory;
    }
    std::shared_ptr<IEc> ec;
    if (ec_factory)
        ec = ec_factory(ec_backend);
    else
        ec = simulation_mode() ? make_sim_ec() : make_real_ec(ec_backend);
    if (!ec) {
        if (err)
            *err = "无法创建 EC 后端";
        return false;
    }
    std::string why;
    if (!ec->init(&why)) {
        if (err)
            *err = why;
        // A failed init must not leave a half-initialised backend owned by the
        // engine until the next reload or process exit.
        ec.reset();
        return false;
    }

    std::shared_ptr<ISensors> sensors;
    if (sensors_factory)
        sensors = sensors_factory(cpu_temp_source, temp_source);
    else
        sensors = simulation_mode() ? make_sim_sensors()
                                    : make_real_sensors(cpu_temp_source, temp_source);
    if (!sensors) {
        if (err)
            *err = "无法创建传感器后端";
        const HandBack hb = hand_back_auto(*ec);
        (void)hb;
        ec.reset();
        return false;
    }
    auto control = std::make_shared<Control>(cfg_, *ec, *sensors, &curves_);
    if (!control->probe(&why)) {
        control.reset();
        // probe() may have left the fans in manual mode; hand them back first.
        const HandBack hb = hand_back_auto(*ec);
        if (err) {
            *err = why;
            if (hb == HandBack::Failed)
                *err += "；交还 EC 自动控制失败，请立即检查风扇状态";
            else if (hb == HandBack::Unconfirmed)
                *err += "；交还 EC 自动控制未确认，请检查风扇状态";
        }
        ec.reset();
        sensors.reset();
        return false;
    }

    if (have_cache)
        control->seed_snapshot(previous);
    // P2-1: always take the first sample immediately. It runs on the new
    // sampler worker thread (never the UI thread); if the immediate read fails,
    // sampler_loop keeps the probe() reading, counts the failure and applies the
    // normal fault policy (3 consecutive failures / frozen-reading limit ->
    // halt software control and hand both fans back to EC auto).
    control->start(true);
    const std::string backend = ec->backend();
    const std::string temp_source_name = sensors->temp_source_name();
    {
        std::lock_guard lock(state_mu_);
        ec_ = std::move(ec);
        sensors_ = std::move(sensors);
        control_ = std::move(control);
        backend_ = backend;
        temp_source_ = temp_source_name;
    }
    auto_restore_failed_.store(false, std::memory_order_release);
    auto_restore_unconfirmed_.store(false, std::memory_order_release);
    running_.store(true, std::memory_order_release);
    logf("control started ({} backend)", backend);
    return true;
}

bool Engine::update_curves(const Curves& curves, std::string* err, bool rearm_force_cooling) {
    std::lock_guard op_lock(op_mu_);
    std::shared_ptr<Control> control;
    {
        std::lock_guard lock(state_mu_);
        if (!running_.load(std::memory_order_acquire) || !control_) {
            if (err)
                *err = "engine is not running";
            return false;
        }
        control = control_;
    }
    // Validate here as well: callers other than the curve editor (or a future
    // hot-update path) must not be able to install a curve that save_curves()
    // would reject. The engine keeps running with the previous settings.
    if (!validate_curves(curves)) {
        if (err)
            *err = "曲线设置超出允许范围或无效（详见 cfc.log）";
        return false;
    }
    Curves prepared = curves;
    prepared.cpu.rebuild_cache();
    prepared.gpu.rebuild_cache();
    // A fault latch is permanent for this Control instance: its worker threads
    // have already exited and handed the fans back to EC auto. Relaunching those
    // threads after swapping curves would return success while nothing controls
    // the fans. Reject the hot update and require a reload instead.
    if (control->halted()) {
        if (err)
            *err = "控制已因传感器或 EC 故障停止；新曲线已保存但未应用到运行中的引擎，请修复后重新加载";
        log("curve hot update rejected: control is latched in a fault state");
        return false;
    }
    FanAssistConfig previous_assist;
    {
        std::lock_guard lock(state_mu_);
        previous_assist = curves_.fan_assist;
    }
    // Curve settings do not require reopening sensors, releasing the EC
    // to auto, or rebuilding Control's power histories. Stop the workers,
    // replace the shared Curves object, reset only transient rule latches, then
    // sample immediately. Snapshot temperatures and duties remain visible.
    control->stop();
    if (control->halted()) {
        if (err)
            *err = "控制已因传感器或 EC 故障停止；新曲线已保存但未应用到运行中的引擎，请修复后重新加载";
        log("curve hot update rejected after stop: control is latched in a fault state");
        return false;
    }
    {
        std::lock_guard lock(state_mu_);
        curves_ = std::move(prepared);
    }
    control->prepare_for_curves_update(previous_assist, rearm_force_cooling);
    control->start(true);
    log("fan settings updated in place");
    return true;
}

void Engine::stop() {
    std::lock_guard op_lock(op_mu_);
    stop_locked();
}

void Engine::stop_locked() {
    std::shared_ptr<Control> control;
    std::shared_ptr<IEc> ec;
    std::shared_ptr<ISensors> sensors;
    bool was_running = false;
    {
        std::lock_guard lock(state_mu_);
        control = std::move(control_);
        ec = std::move(ec_);
        sensors = std::move(sensors_);
        was_running = running_.load(std::memory_order_acquire);
    }
    if (control) {
        const Snapshot snap = control->snapshot();
        control->stop();
        {
            std::lock_guard lock(state_mu_);
            last_snap_ = snap;
        }
        control.reset();
    }
    if (ec) {
        // Only a backend that completed init/start may be handed back to auto.
        // Calling set_auto on a half-initialised PawnIO backend would dereference
        // a null execute entry point.
        if (was_running)
            hand_back_auto(*ec);
        ec.reset();
    }
    sensors.reset();
    running_.store(false, std::memory_order_release);
}

Engine::HandBack Engine::hand_back_auto(IEc& ec) {
    int r1 = -1;
    int r2 = -1;
    // 0 = directly confirmed auto; kEcAutoUnconfirmed = accepted but readback
    // still matched manual duty, so retry; kEcAutoInferred = accepted with duty
    // movement only (no direct Auto field), which cannot become a direct
    // confirmation by retrying the same command, so it is classified as
    // unconfirmed without extra writes.
    const auto needs_retry = [](int r) { return r != 0 && r != kEcAutoInferred; };
    for (int attempt = 1; attempt <= 3 && (needs_retry(r1) || needs_retry(r2)); ++attempt) {
        if (needs_retry(r1))
            r1 = ec.set_auto(1);
        if (needs_retry(r2))
            r2 = ec.set_auto(2);
        if ((needs_retry(r1) || needs_retry(r2)) && attempt < 3)
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }
    const auto text = [](int r) -> const char* {
        if (r == 0)
            return "auto";
        if (r == kEcAutoInferred)
            return "INFERRED (duty change only, not confirmed)";
        if (r == kEcAutoUnconfirmed)
            return "UNCONFIRMED";
        if (r == kEcTimeout)
            return "TIMEOUT";
        return "FAILED";
    };
    const auto hard_failure = [](int r) {
        return r != 0 && r != kEcAutoUnconfirmed && r != kEcAutoInferred;
    };
    const bool failed = hard_failure(r1) || hard_failure(r2);
    const bool inferred = !failed && (r1 == kEcAutoInferred || r2 == kEcAutoInferred);
    const bool unconfirmed =
        !failed && (inferred || r1 == kEcAutoUnconfirmed || r2 == kEcAutoUnconfirmed);
    auto_restore_failed_.store(failed, std::memory_order_release);
    auto_restore_unconfirmed_.store(unconfirmed, std::memory_order_release);
    if (failed) {
        errorf("failed to hand both fans back to EC auto (fan1 {}, fan2 {})",
               text(r1), text(r2));
        return HandBack::Failed;
    }
    if (unconfirmed) {
        if (inferred) {
            errorf("EC auto hand-back could not be directly confirmed after up to 3 attempts "
                   "(fan1 {}, fan2 {}); duty readback is indirect evidence only, and the "
                   "interface has no direct Auto/Manual state field - firmware Auto mode may "
                   "not be active",
                   text(r1), text(r2));
        } else {
            errorf("EC auto hand-back accepted but not confirmed by readback after 3 attempts "
                   "(fan1 {}, fan2 {})",
                   text(r1), text(r2));
        }
        return HandBack::Unconfirmed;
    }
    log("fans restored to EC auto");
    return HandBack::Confirmed;
}

Snapshot Engine::snapshot() const {
    std::shared_ptr<Control> control;
    {
        std::lock_guard lock(state_mu_);
        control = control_;
        if (!control)
            return last_snap_;
    }
    return control->snapshot();
}

std::uint64_t Engine::snapshot_sequence() const {
    std::shared_ptr<Control> control;
    {
        std::lock_guard lock(state_mu_);
        control = control_;
    }
    return control ? control->snapshot_sequence() : 0;
}

std::optional<Config> Engine::config() const {
    std::lock_guard lock(state_mu_);
    if (running_.load(std::memory_order_acquire) || cfg_loaded_)
        return cfg_;
    return std::nullopt;
}

std::string Engine::backend() const {
    std::lock_guard lock(state_mu_);
    return backend_;
}

std::string Engine::temp_source() const {
    std::lock_guard lock(state_mu_);
    return temp_source_;
}

Curves Engine::curves() const {
    std::lock_guard lock(state_mu_);
    return curves_;
}

std::string Engine::curve_warning() const {
    std::lock_guard lock(state_mu_);
    return curve_warning_;
}

bool Engine::show_rpm() const {
    std::lock_guard lock(state_mu_);
    return curves_.show_rpm;
}

bool Engine::show_power() const {
    std::lock_guard lock(state_mu_);
    return curves_.show_power;
}

} // namespace cfc