// ACPI WMI fan interface (\_SB.WMI.WMBB, PNP0C14), no third-party driver.
//
// The BIOS executes the EC mailbox access itself, under its own EC.PATM mutex,
// so this path is serialized with Windows' ACPI EC driver and works with HVCI.
#pragma once

#include <cstddef>
#include <cstdint>
#include <string>

namespace cfc::wmi {

struct FanInfo {
    int duty = -1;     // raw 0-255
    int local_c = -1;  // EC local temperature, -1 when invalid
    int remote_c = -1; // EC remote temperature, -1 when invalid
};

// Opens the WMI block and probes both fans. Safe to call repeatedly.
bool open(std::string* err);
void close();
bool available();
// True after any native WMI call exceeded its deadline. All further calls fail
// immediately; the hung worker is detached because an ACPI call cannot be
// cancelled safely in-process.
bool unresponsive();

// Explicit session recovery used by a reload: succeeds only when the previous
// timed-out native call has actually returned and the supervisor worker is idle
// again. On success the unresponsive latch is cleared so a fresh open() can
// probe the BIOS interface; on failure the latch stays and false is returned.
bool try_recover_session();

bool read_fan_info(int fan, FanInfo* out);              // fan 1 or 2
bool read_device(std::uint8_t* out, std::size_t size);  // method 0x0C, 256 bytes
bool set_duty(int d1, int d2);                          // 0-255; fans 3/4 follow d2
bool set_auto(unsigned mask);                           // bit0..3 = fans 1..4

} // namespace cfc::wmi
