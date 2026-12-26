// Test-only tuning knobs for the real Windows sensor backend.
#pragma once

#include <chrono>
#include <cstdint>
#include <vector>

namespace cfc::sensors_test {

// TTL of the cached hottest-core scan used by the "auto" CPU temperature
// source. Default 5000 ms. Passing <= 0 restores the default.
void set_core_scan_ttl(std::chrono::milliseconds ttl);
std::chrono::milliseconds core_scan_ttl();

// Replaces the processor topology captured by open_msr() and makes the core
// scan skip SetThreadGroupAffinity (no real logical CPU needs to exist at the
// simulated index). Call before opening the sensor; clear after destroying it.
void set_test_topology(std::vector<std::uint32_t> logical_per_group);
void clear_test_topology();
bool test_topology_active();
std::vector<std::uint32_t> test_topology();

// Skips real GPU detection (NVML / nvidia-smi) so tests never touch the host
// GPU driver. detect_gpu() reports Absent while enabled.
void set_disable_gpu_detection_for_test(bool disable);
bool gpu_detection_disabled();

} // namespace cfc::sensors_test