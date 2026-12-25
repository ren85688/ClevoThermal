#include "fan_policy.hpp"

#include <algorithm>

namespace cfc {
namespace {

bool range(int value, int low, int high) { return value >= low && value <= high; }

bool elapsed_ms(std::uint64_t now_ns, std::uint64_t since_ns, int delay_ms) {
    if (delay_ms <= 0)
        return true;
    return now_ns >= since_ns &&
           now_ns - since_ns >= static_cast<std::uint64_t>(delay_ms) * 1'000'000ULL;
}

} // namespace

bool valid_fan_assist(const FanAssistConfig& c) {
    if (!range(c.cpu_temp_trigger, 0, 120) || !range(c.gpu_temp_trigger, 0, 120) ||
        !range(c.gpu_assist_max_temp, 0, 120) || !range(c.cpu_assist_max_temp, 0, 120))
        return false;
    if (!range(c.cpu_duty_trigger, 1, 100) || !range(c.gpu_duty_trigger, 1, 100) ||
        !range(c.level2_duty, 1, 100) || !range(c.level3_duty, 1, 100))
        return false;
    if (c.level2_duty < c.cpu_duty_trigger || c.level2_duty < c.gpu_duty_trigger ||
        c.level3_duty < c.level2_duty)
        return false;
    if (!range(c.cpu_to_gpu_level1, 0, 50) || !range(c.cpu_to_gpu_level2, 0, 50) ||
        !range(c.cpu_to_gpu_level3, 0, 50) || !range(c.gpu_to_cpu_level1, 0, 50) ||
        !range(c.gpu_to_cpu_level2, 0, 50) || !range(c.gpu_to_cpu_level3, 0, 50))
        return false;
    if (!range(c.trigger_delay_ms, 0, 600000) || !range(c.release_delay_ms, 0, 600000) ||
        !range(c.release_hysteresis, 0, 30))
        return false;
    return c.cpu_to_gpu_level2 >= c.cpu_to_gpu_level1 &&
           c.cpu_to_gpu_level3 >= c.cpu_to_gpu_level2 &&
           c.gpu_to_cpu_level2 >= c.gpu_to_cpu_level1 &&
           c.gpu_to_cpu_level3 >= c.gpu_to_cpu_level2;
}

bool valid_force_cooling(const ForceCoolingConfig& c) {
    return range(c.target_temp, 0, 150);
}

void FanPolicy::reset() {
    reset_assist();
    reset_force_cooling();
}

void FanPolicy::reset_assist() {
    cpu_to_gpu_ = {};
    gpu_to_cpu_ = {};
}

void FanPolicy::reset_force_cooling() {
    force_active_ = false;
    force_completed_ = false;
}

PolicyOutput FanPolicy::evaluate(const FanAssistConfig& assist, const ForceCoolingConfig& force,
                                 const FanPolicyInput& in, std::uint64_t now_ns) {
    PolicyOutput out;

    // ---- Force Cooling -----------------------------------------------------
    if (!force.enabled) {
        force_active_ = false;
        force_completed_ = false;
    } else if (force_completed_) {
        // The manual request was cancelled or finished. Wait for it to be
        // switched off instead of starting another run by temperature.
        out.force_cooling_finished = true;
    } else {
        const bool cpu_fresh = in.cpu_state == TempReadState::Fresh;
        const bool gpu_fresh = in.gpu_state == TempReadState::Fresh;
        const bool hot = (cpu_fresh && in.cpu_temp >= force.target_temp) ||
                         (gpu_fresh && in.gpu_temp >= force.target_temp);
        // Fresh evidence of both sides being cool. A missing or idle-paused GPU
        // reading is not cold for this safety override: during idle pausing the
        // cached GPU value can be stale if a workload starts again. The sampler
        // resumes GPU metering while Force Cooling is enabled.
        const bool cpu_below = cpu_fresh && in.cpu_temp < force.target_temp;
        bool gpu_below = true;
        if (in.gpu_state != TempReadState::Absent) {
            gpu_below = in.gpu_state == TempReadState::Fresh &&
                        in.gpu_temp < force.target_temp;
        }
        const bool both_below = cpu_below && gpu_below;
        if (!force_active_) {
            // Manual ON first checks temperature instead of blindly ramping up.
            // One hot source starts the full override; confirmed-cool readings
            // cancel the request; missing readings leave it pending.
            if (hot) {
                force_active_ = true;
            } else if (both_below) {
                force_completed_ = true;
                out.force_cooling_finished = true;
            }
        } else if (both_below) {
            force_active_ = false;
            force_completed_ = true;
            out.force_cooling_finished = true;
        }
    }
    out.force_cooling = force_active_;

    // ---- Fan Assist --------------------------------------------------------
    // Fan Assist is applied after curve targets. It never uses its own output as
    // feedback: inputs are the unassisted base targets reported by fan threads.
    if (!assist.enabled) {
        cpu_to_gpu_ = {};
        gpu_to_cpu_ = {};
        return out;
    }

    const auto update = [&](Latch& latch, bool direction, TempReadState primary_state,
                            int primary_temp, int primary_duty, int duty_trigger, int temp_trigger,
                            TempReadState aux_state, int aux_temp, int aux_max) {
        if (!direction) {
            latch = {};
            return;
        }
        const int hyst = assist.release_hysteresis;
        const bool start = primary_state == TempReadState::Fresh &&
                           aux_state == TempReadState::Fresh &&
                           primary_temp >= temp_trigger && primary_duty >= duty_trigger &&
                           aux_temp <= aux_max;
        const int duty_release = std::max(0, duty_trigger - hyst);
        // Clamp to 0 too: a low temp_trigger with a large hysteresis would
        // otherwise drive the release threshold negative, and a primary_temp
        // that is always >= it could never release through the temperature leg.
        const int temp_release = std::max(0, temp_trigger - hyst);
        const bool primary_holds =
            primary_state == TempReadState::Fresh &&
            (hyst == 0 ? primary_duty >= duty_release : primary_duty > duty_release) &&
            (hyst == 0 ? primary_temp >= temp_release : primary_temp > temp_release);
        const bool aux_holds =
            aux_state == TempReadState::Fresh
                ? aux_temp <= aux_max + hyst
                : aux_state == TempReadState::IdleKnown && aux_temp <= aux_max + hyst;
        const bool hold = primary_holds && aux_holds;

        if (!latch.active) {
            latch.release_pending = false;
            if (start) {
                if (!latch.trigger_pending) {
                    latch.trigger_pending = true;
                    latch.trigger_since_ns = now_ns;
                }
                if (elapsed_ms(now_ns, latch.trigger_since_ns, assist.trigger_delay_ms)) {
                    latch.active = true;
                    latch.trigger_pending = false;
                    latch.release_since_ns = 0;
                }
            } else {
                latch.trigger_pending = false;
            }
        } else {
            latch.trigger_pending = false;
            if (hold) {
                latch.release_pending = false;
            } else {
                if (!latch.release_pending) {
                    latch.release_pending = true;
                    latch.release_since_ns = now_ns;
                }
                if (elapsed_ms(now_ns, latch.release_since_ns, assist.release_delay_ms)) {
                    latch.active = false;
                    latch.release_pending = false;
                }
            }
        }
    };

    update(cpu_to_gpu_, assist.cpu_to_gpu, in.cpu_state, in.cpu_temp, in.cpu_base_target,
           assist.cpu_duty_trigger, assist.cpu_temp_trigger, in.gpu_state, in.gpu_temp,
           assist.gpu_assist_max_temp);
    update(gpu_to_cpu_, assist.gpu_to_cpu, in.gpu_state, in.gpu_temp, in.gpu_base_target,
           assist.gpu_duty_trigger, assist.gpu_temp_trigger, in.cpu_state, in.cpu_temp,
           assist.cpu_assist_max_temp);

    const auto level = [&](const Latch& latch, int primary_duty, const int trigger, const int l1,
                           const int l2, const int l3) {
        if (!latch.active)
            return 0;
        const int effective_duty = std::max(primary_duty, trigger);
        if (effective_duty >= assist.level3_duty)
            return l3;
        if (effective_duty >= assist.level2_duty)
            return l2;
        return l1;
    };

    out.assist_active[1] = cpu_to_gpu_.active;
    out.assist_active[0] = gpu_to_cpu_.active;
    if (out.assist_active[1])
        out.assist_add[1] =
            level(cpu_to_gpu_, in.cpu_base_target, assist.cpu_duty_trigger,
                  assist.cpu_to_gpu_level1, assist.cpu_to_gpu_level2, assist.cpu_to_gpu_level3);
    if (out.assist_active[0])
        out.assist_add[0] =
            level(gpu_to_cpu_, in.gpu_base_target, assist.gpu_duty_trigger,
                  assist.gpu_to_cpu_level1, assist.gpu_to_cpu_level2, assist.gpu_to_cpu_level3);
    return out;
}

} // namespace cfc
