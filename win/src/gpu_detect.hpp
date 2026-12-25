#pragma once

#include "sensors.hpp"

namespace cfc {

// NVML return codes used by the GPU probe. Values copied from NVIDIA's nvml.h
// (enum nvmlReturn_enum, NVML API reference):
//   NVML_SUCCESS                   = 0
//   NVML_ERROR_ALREADY_INITIALIZED = 5  (deprecated: init is ref-counted)
//   NVML_ERROR_NOT_FOUND           = 6
// nvml.dll is loaded dynamically at run time and the CUDA/NVML SDK headers are
// not a build dependency, so the codes live in one place instead of bare
// numbers scattered through the backend.
namespace nvml_rc {
inline constexpr int kSuccess = 0;
inline constexpr int kAlreadyInitialized = 5;
inline constexpr int kNotFound = 6;
} // namespace nvml_rc

// Outcome of the NVML probe used by the real GPU backend.
//   Present   : nvmlInit_v2 succeeded and device 0 was found.
//   NoDevice  : nvmlInit_v2 succeeded but device 0 does not exist (driver
//               answered authoritatively that there is no GPU).
//   NoLibrary : nvml.dll itself is confirmed absent from System32. A
//               LoadLibraryEx ERROR_MOD_NOT_FOUND alone is not enough: the DLL
//               may exist while one of its dependencies is missing.
//   Failed    : the DLL exists but failed to load (including missing
//               dependencies), missed exports, nvmlInit failed, or device 0
//               query failed for a non-absence reason.
enum class NvmlProbe { Present, NoDevice, NoLibrary, Failed };

// Raw nvmlInit_v2 return code: only NVML_SUCCESS (0) means NVML is usable.
// Every other code - including the deprecated NVML_ERROR_ALREADY_INITIALIZED
// (5) - leaves the GPU state Unknown rather than concluding absence.
inline bool nvml_init_succeeded(int rc) { return rc == nvml_rc::kSuccess; }

// Raw nvmlDeviceGetHandleByIndex_v2(0, &dev) return code, plus whether a
// non-null handle came back:
//   NVML_SUCCESS (0) with a handle -> Present
//   NVML_ERROR_NOT_FOUND (6)       -> NoDevice (authoritative absence)
//   anything else, including code 5 (NVML_ERROR_ALREADY_INITIALIZED, which is
//   NOT "not found")               -> Failed (callers treat this as Unknown)
inline NvmlProbe classify_nvml_handle_result(int rc, bool handle_valid) {
    if (rc == nvml_rc::kSuccess && handle_valid)
        return NvmlProbe::Present;
    if (rc == nvml_rc::kNotFound)
        return NvmlProbe::NoDevice;
    return NvmlProbe::Failed;
}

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

// Classify a failed LoadLibraryEx("nvml.dll", ..., LOAD_LIBRARY_SEARCH_SYSTEM32).
// nvml_file_present/file_state_known describe an independent probe of
// System32\nvml.dll. Only a confirmed missing target file is NoLibrary; a
// present file (for example, ERROR_MOD_NOT_FOUND because a dependency is
// missing) or an inconclusive filesystem check is Failed so callers keep the
// GPU state Unknown instead of switching fan 2 to the CPU-only curve.
inline NvmlProbe classify_nvml_load_failure(bool nvml_file_present, bool file_state_known) {
    if (file_state_known && !nvml_file_present)
        return NvmlProbe::NoLibrary;
    return NvmlProbe::Failed;
}

// Exports that must exist before nvmlInit_v2 is called. nvmlShutdown is
// required so a successful init always has a matching shutdown path.
// nvmlDeviceGetName remains optional.
inline bool nvml_required_exports_present(bool init, bool shutdown, bool handle, bool temp,
                                          bool power, bool util) {
    return init && shutdown && handle && temp && power && util;
}

} // namespace cfc