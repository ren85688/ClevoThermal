// MSR access through PawnIO IntelMSR.driver module.
#pragma once

#include <cstdint>
#include <functional>
#include <memory>
#include <string>

namespace cfc::msr {

// Test seam: replaces the PawnIO DLL/module layer and ioctl_read_msr for every
// Session constructed afterwards. Empty callbacks use the real PawnIO
// IntelMSR module. Callbacks follow HRESULT conventions (negative = FAILED).
// Only change hooks while no Session call is in flight.
struct TestHooks {
    std::function<long(void** handle)> open;
    std::function<long(void* handle, std::uint32_t index, std::uint64_t* value)> read_msr;
    std::function<long(void* handle)> close;
};
void set_test_hooks(TestHooks hooks);

// One MSR session with two isolated channels, each owning its own PawnIO
// handle + module instance and its own mutex:
//   * critical: CPU temperature reads (safety path)
//   * auxiliary: RAPL energy counter and diagnostics; opened lazily on first
//     use. A blocked/hung auxiliary call can never hold the critical lock.
// A Session is owned by one CpuSensors instance; Reload creates a fresh Session
// (fresh handles) so a stuck old worker cannot block the new generation.
class Session {
public:
    Session();
    ~Session();
    Session(const Session&) = delete;
    Session& operator=(const Session&) = delete;

    // Opens the critical channel. Must be called before read().
    bool init(std::string* err);

    // Critical channel: reads one MSR. Returns false when PawnIO is
    // unavailable, the channel failed to open or the MSR is rejected.
    bool read(std::uint32_t index, std::uint64_t* value);

    // Auxiliary channel (energy/debug). Failure is cached for this Session so
    // an unavailable auxiliary channel is not retried on every sample.
    bool read_aux(std::uint32_t index, std::uint64_t* value);
    bool aux_unavailable() const;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace cfc::msr