#pragma once

#include "sensors.hpp"

namespace cfc {

// Outcome of the NVML probe used by the real GPU backend.
//   Present   : nvmlInit_v2 succeeded and device 0 was found.
//   NoDevice  : nvmlInit_v2 succeeded but device 0 does not exist (driver
//               answered authoritatively that there is no GPU).
//   NoLibrary : nvml.dll itself is not installed (LoadLibraryEx reports file
//               not found).
//   Failed    : the DLL exists but failed to load, missed exports, nvmlInit
//               failed, or device 0 query failed for a non-absence reason.
enum class NvmlProbe { Present, NoDevice, NoLibrary, Failed };

// Pure decision table shared by the real backend and its unit tests.
// Only two cases are conclusive absence:
//   1. NVML initialized successfully and reported no device at index 0.
//   2. No NVIDIA driver interface exists at all (neither nvml.dll nor
//      nvidia-smi.exe), i.e. the machine has no NVIDIA driver stack to read.
// Timeouts, a present-but-broken driver, missing exports and init failures are
// Unknown so callers keep the GPU-aware safe fan policy instead of silently
// switching to the CPU-only curve.
inline GpuPresence classify_gpu_detection(NvmlProbe nvml, bool smi_found, bool smi_query_ok,
                                          bool smi_has_name) {
    if (nvml == NvmlProbe::Present)
        return GpuPresence::Present;
    if (smi_found && smi_query_ok && smi_has_name)
        return GpuPresence::Present;
    if (nvml == NvmlProbe::NoDevice)
        return GpuPresence::Absent;
    if (!smi_found && nvml == NvmlProbe::NoLibrary)
        return GpuPresence::Absent;
    return GpuPresence::Unknown;
}

} // namespace cfc