// EC access layer, Windows backend.
#pragma once

#include <memory>
#include <mutex>
#include <string>

namespace cfc {

// Returned by timed EC wrappers when an operation exceeded its deadline. A
// timed-out backend is permanently marked unresponsive: the in-flight native
// call cannot be safely cancelled and the hardware state is uncertain.
inline constexpr int kEcTimeout = -2;

// Returned when the backend accepted a request to hand a fan back to firmware
// automatic control but a readback could not confirm that it took effect. The
// hardware state is uncertain: callers must not report the hand-back as done.
inline constexpr int kEcAutoUnconfirmed = -3;

// Why an EC backend is unresponsive. ONLY Timeout means a native call exceeded
// its deadline and may still be in flight (hardware state uncertain). The other
// kinds mean the backend answered but the fan did not follow the written duty,
// so they must never be reported as an EC timeout.
enum class EcFault {
    None = 0,
    Timeout,        // timed wrapper deadline expired
    VerifyMismatch, // duty readback did not follow the written duty
    ReadbackFailed, // duty readback query failed repeatedly
    WriteFailed,    // duty writes were rejected repeatedly
};

inline const char* ec_fault_name(EcFault fault) {
    switch (fault) {
    case EcFault::None:
        return "none";
    case EcFault::Timeout:
        return "timeout";
    case EcFault::VerifyMismatch:
        return "duty readback mismatch";
    case EcFault::ReadbackFailed:
        return "duty readback failed";
    case EcFault::WriteFailed:
        return "duty write failed";
    }
    return "unknown";
}

// Interface kept close to the original Ec class so the control law is unchanged.
class IEc {
public:
    virtual ~IEc() = default;

    // Loads the driver and checks that the EC answers. False is fatal.
    virtual bool init(std::string* err) = 0;

    // fan is 1 (CPU) or 2 (GPU); percent is 0-100.
    virtual int set_speed(int fan, int percent) = 0;
    virtual int set_auto(int fan) = 0;
    virtual bool unresponsive() const { return false; }
    // Cause of unresponsive(); meaningful while unresponsive() is true.
    virtual EcFault fault_kind() const { return EcFault::None; }

    // Reads both tachometers in one backend transaction. Some interfaces (WMI
    // 0x0C, DCHU _DSM) return both fans in the same buffer, so querying them
    // separately used to duplicate the EC/ACPI round trip every sample. On
    // failure both outputs are set to -1. A successful read may still report 0
    // RPM for a stopped fan.
    virtual bool read_rpms(int* fan1_rpm, int* fan2_rpm) = 0;

    virtual const char* backend() const = 0;
};

std::unique_ptr<IEc> make_real_ec(const std::string& backend = "auto");
std::unique_ptr<IEc> make_wmi_ec();
std::unique_ptr<IEc> make_sim_ec();

} // namespace cfc
