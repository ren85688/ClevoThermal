// EC access layer, Windows backend.
#pragma once

#include <memory>
#include <mutex>
#include <string>

namespace cfc {

// Interface kept close to the original Ec class so the control law is unchanged.
class IEc {
public:
    virtual ~IEc() = default;

    // Loads the driver and checks that the EC answers. False is fatal.
    virtual bool init(std::string* err) = 0;

    // fan is 1 (CPU) or 2 (GPU); percent is 0-100.
    virtual int set_speed(int fan, int percent) = 0;
    virtual int set_auto(int fan) = 0;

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
