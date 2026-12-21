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
    return range(c.cpu_temp, 0, 150) && range(c.gpu_temp, 0, 150) &&
           range(c.hysteresis, 0, 50) && range(c.trigger_delay_ms, 0, 600000) &&
           range(c.release_delay_ms, 0, 600000);
}

void FanPolicy::reset() {
    cpu_to_gpu_ = {};
    gpu_to_cpu_ = {};
    force_ = {};
}

PolicyOutput FanPolicy::evaluate(const FanAssistConfig& assist, const ForceCoolingConfig& force,
                                 const FanPolicyInput& in, std::uint64_t now_ns) {
    PolicyOutput out;

    // ---- Force Cooling -----------------------------------------------------
    if (!force.enabled) {
        force_ = {};
    } else {
        const bool cpu_hot =
            in.cpu_state == TempReadState::Fresh && in.cpu_temp >= force.cpu_temp;
        const bool gpu_hot =
            in.gpu_state == TempReadState::Fresh && in.gpu_temp >= force.gpu_temp;

        if (!force_.active) {
            force_.release_pending = false;
            if (cpu_hot || gpu_hot) {
                if (!force_.trigger_pending) {
                    force_.trigger_pending = true;
                    force_.trigger_since_ns = now_ns;
                }
                if (elapsed_ms(now_ns, force_.trigger_since_ns, force.trigger_delay_ms)) {
                    force_.active = true;
                    force_.trigger_pending = false;
                    force_.release_since_ns = 0;
                }
            } else {
                force_.trigger_pending = false;
            }
        } else {
            // Release needs positive evidence that every monitored heat source is
            // cool. A stale CPU/GPU reading keeps force cooling on; a GPU that is
            // truly absent is ignored, while an intentionally idle-paused GPU's
            // last low reading is still usable.
            const int cpu_release =
                std::max(0, force.cpu_temp - force.hysteresis);
            const bool cpu_safe =
                in.cpu_state == TempReadState::Fresh && in.cpu_temp <= cpu_release;
            bool gpu_safe = true;
            if (in.gpu_state != TempReadState::Absent) {
                const int gpu_release = std::max(0, force.gpu_temp - force.hysteresis);
                gpu_safe = (in.gpu_state == TempReadState::Fresh ||
                            in.gpu_state == TempReadState::IdleKnown) &&
                           in.gpu_temp <= gpu_release;
            }
            if (cpu_safe && gpu_safe) {
                if (!force_.release_pending) {
                    force_.release_pending = true;
                    force_.release_since_ns = now_ns;
                }
                if (elapsed_ms(now_ns, force_.release_since_ns, force.release_delay_ms)) {
                    force_.active = false;
                    force_.release_pending = false;
                }
            } else {
                force_.release_pending = false;
            }
        }
        out.force_cooling = force_.active;
    }

    // ---- Fan Assist --------------------------------------------------------
    // Fan Assist is applied after curve targets. It never uses its own output as
    // feedback: inputs are the unassisted base targets reported by fan threads.
    if (!assist.enabled || !in.curve_mode) {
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
        const int temp_release = temp_trigger - hyst;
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
