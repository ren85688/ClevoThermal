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

// Returned when the auto command was accepted by the interface and the duty
// readback moved away from the last manually written duty, but the interface
// has no reliable direct Auto/Manual state field. This is indirect evidence
// only: callers must keep the hand-back protection in place and report the
// hardware state as unconfirmed, never as a confirmed Auto restore.
inline constexpr int kEcAutoInferred = -4;

// Explicit hand-back state. Duty movement alone can only ever reach
// InferredByDuty; DirectConfirmed requires a reliable direct status field.
enum class AutoHandBackState {
    NotSent = 0,       // no command sent (no manual takeover, or pre-send failure)
    CommandSent,       // command was sent but the interface did not accept it
    CommandAccepted,   // interface accepted the command; not directly confirmed
    DirectConfirmed,   // direct Auto/Manual state field confirmed Auto
    InferredByDuty,    // only indirect evidence: duty moved away from manual duty
    Unconfirmed,       // accepted, but no confirming evidence / readback unavailable
};

inline const char* auto_hand_back_state_name(AutoHandBackState state) {
    switch (state) {
    case AutoHandBackState::NotSent:
        return "not sent";
    case AutoHandBackState::CommandSent:
        return "sent (not accepted)";
    case AutoHandBackState::CommandAccepted:
        return "command accepted (not directly confirmed)";
    case AutoHandBackState::DirectConfirmed:
        return "directly confirmed";
    case AutoHandBackState::InferredByDuty:
        return "inferred from duty change only";
    case AutoHandBackState::Unconfirmed:
        return "unconfirmed";
    }
    return "unknown";
}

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
    // Optional grouped duty update. Backends which cannot write atomically keep
    // the sequential fallback; the WMI backend overrides with one EC write.
    virtual int set_speed_pair(int first, int second) {
        const int r1 = set_speed(1, first);
        return r1 == 0 ? set_speed(2, second) : r1;
    }
    virtual bool supports_speed_pair() const { return false; }
    virtual int set_auto(int fan) = 0;
    // Last hand-back verification state for a fan (1 or 2). Backends without a
    // state machine keep the conservative default.
    virtual AutoHandBackState auto_hand_back_state(int /*fan*/) const {
        return AutoHandBackState::Unconfirmed;
    }
    virtual bool unresponsive() const { return false; }
    // Cause of unresponsive(); meaningful while unresponsive() is true.
    virtual EcFault fault_kind() const { return EcFault::None; }

    // True when the backend exposes a tachometer read path that can be polled
    // without sharing the blocking transport used for fan duty control. A
    // backend that returns false reports RPM reads as unavailable (outputs -1,
    // read_rpms() returns false) without issuing any hardware transaction, so
    // display-only RPM polling can never delay or fault fan control.
    virtual bool supports_rpm() const { return true; }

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
