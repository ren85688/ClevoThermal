// Bounded-deadline wrapper for MSR/PawnIO/NVML sensor backends.
#pragma once

#include "sensors.hpp"

#include <chrono>
#include <memory>

namespace cfc {

// Longer than the nvidia-smi child timeout (5000 ms), so the existing process
// timeout can return a normal QueryStatus::Timeout before this outer deadline.
inline constexpr std::chrono::milliseconds kDefaultSensorTimeout{6000};

std::unique_ptr<ISensors> make_timed_sensors(
    std::unique_ptr<ISensors> inner,
    std::chrono::milliseconds timeout = kDefaultSensorTimeout,
    bool process_lifetime_latch = true);

// Test hook: clears the process-lifetime "sensor backend timed out" latch that
// make_timed_sensors() consults. Never call from production code.
void reset_sensor_timeout_latch_for_testing();

} // namespace cfc
