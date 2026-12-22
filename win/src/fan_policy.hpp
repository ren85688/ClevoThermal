// Fan Assist and Force Cooling: pure policy evaluated once per sampler snapshot.
// The policy only decides extra PWM / a full-speed override. Fan threads still
// own slew limiting, EC writes, and the backend's legal 0-100% range.
#pragma once

#include <cstdint>

namespace cfc {

enum class TempReadState {
    Absent,    // no such sensor/GPU on this machine
    Fresh,     // a valid reading was obtained in this sample
    IdleKnown, // GPU was intentionally put to sleep after a low reading
    Stale,     // expected sensor, but this sample has no trustworthy reading
};

struct FanAssistConfig {
    bool enabled = false;
    bool cpu_to_gpu = true; // CPU fan near full -> boost GPU fan
    bool gpu_to_cpu = true; // GPU fan near full -> boost CPU fan

    int cpu_temp_trigger = 85; // C, primary CPU heat source
    int gpu_temp_trigger = 78; // C, primary GPU heat source
    int cpu_duty_trigger = 90; // %, unassisted CPU fan target
    int gpu_duty_trigger = 90; // %, unassisted GPU fan target

    int gpu_assist_max_temp = 70; // C, GPU must be this cool for CPU->GPU assist
    int cpu_assist_max_temp = 70; // C, CPU must be this cool for GPU->CPU assist

    int level2_duty = 95; // primary duty for the second compensation level
    int level3_duty = 100;

    // Extra PWM percentage points for each direction. These are deliberately
    // separate so machines with asymmetric fans can tune them independently.
    int cpu_to_gpu_level1 = 5;
    int cpu_to_gpu_level2 = 10;
    int cpu_to_gpu_level3 = 15;
    int gpu_to_cpu_level1 = 5;
    int gpu_to_cpu_level2 = 10;
    int gpu_to_cpu_level3 = 15;

    int trigger_delay_ms = 2000;
    int release_delay_ms = 5000;
    int release_hysteresis = 5; // shared by primary duty and primary temperature

    bool operator==(const FanAssistConfig&) const = default;
};

struct ForceCoolingConfig {
    bool enabled = false;
    // Manual quick-cool target. Enabling the switch first checks the readings:
    // either heat source at/above target starts the full-speed override; if both
    // are already below it, the request is cancelled. While active, both below
    // target finishes the run. enabled alone never starts from temperature.
    int target_temp = 60;
};

bool valid_fan_assist(const FanAssistConfig& cfg);
bool valid_force_cooling(const ForceCoolingConfig& cfg);

struct FanPolicyInput {
    bool curve_mode = false; // Fan Assist is defined on top of curve mode
    TempReadState cpu_state = TempReadState::Stale;
    TempReadState gpu_state = TempReadState::Absent;
    int cpu_temp = 0;
    int gpu_temp = 0;
    int cpu_base_target = 0; // unassisted, unforced CPU target
    int gpu_base_target = 0;
};

struct PolicyOutput {
    bool force_cooling = false;
    // True while a manually started cooling run has completed and its
    // enabled=true request still needs to be cleared from curve.toml by the UI.
    bool force_cooling_finished = false;
    int assist_add[2] = {0, 0}; // [0] = CPU fan (GPU->CPU), [1] = GPU fan (CPU->GPU)
    bool assist_active[2] = {false, false};
};

class FanPolicy {
public:
    PolicyOutput evaluate(const FanAssistConfig& assist, const ForceCoolingConfig& force,
                          const FanPolicyInput& input, std::uint64_t now_ns);
    void reset();
    // Ordinary curve edits must not cancel an active Force Cooling run. Reset
    // the two policy families independently so callers only discard the state
    // whose configuration actually changed.
    void reset_assist();
    void reset_force_cooling();

private:
    struct Latch {
        bool active = false;
        bool trigger_pending = false;
        bool release_pending = false;
        std::uint64_t trigger_since_ns = 0;
        std::uint64_t release_since_ns = 0;
    };

    Latch cpu_to_gpu_;
    Latch gpu_to_cpu_;
    bool force_active_ = false;
    bool force_completed_ = false;
};

} // namespace cfc
