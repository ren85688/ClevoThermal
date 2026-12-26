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

// Native entry points used by the WMI supervisor (test seam). Every field is
// optional: a null field falls back to the real Win32 function. Tests replace
// them to simulate a failing WMI block or missing exports without touching
// ACPI. Hooks must only be changed while no WMI call is in flight (after
// close()). `symbol` returns WmiOpenBlock / WmiExecuteMethodW / WmiCloseBlock
// with their native signatures (see wmi_acpi.cpp).
struct NativeHooks {
    void* (*load_library)(const wchar_t* name) = nullptr;
    void* (*symbol)(void* lib, const char* name) = nullptr;
    void (*free_library)(void* lib) = nullptr;
};
void set_native_hooks_for_testing(NativeHooks hooks);

// Opens the WMI block and probes both fans. Safe to call repeatedly.
// Init states: untried -> ready, or a retryable failure (WmiOpenBlock error,
// exponential retry backoff) / fatal failure (advapi32 or exports missing).
// close() resets every state, including failures, so the next open() is a
// fresh probe (used by an explicit Reload and by the auto backend's retry).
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
// It only recovers the timeout latch; it does not clear an init failure (call
// close() first, as the reload path does).
bool try_recover_session();

bool read_fan_info(int fan, FanInfo* out);              // fan 1 or 2; duty/temps only, no fan-mode field
bool read_device(std::uint8_t* out, std::size_t size);  // method 0x0C, 256 bytes
bool set_duty(int d1, int d2);                          // 0-255; fans 3/4 follow d2
bool set_auto(unsigned mask);                           // bit0..3 = fans 1..4

} // namespace cfc::wmi