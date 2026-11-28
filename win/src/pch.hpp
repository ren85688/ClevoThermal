// Read-only Intel PCH (southbridge) temperature through PawnIO's
// IntelPCHThermal module. Never touches fan control.
#pragma once

#include <string>

namespace cfc::pch {

// Returns the PCH temperature in whole degrees Celsius. On failure returns
// false and, when why is not null, a short reason.
bool read(int* celsius, std::string* why, unsigned cache_ms = 2000);

// Releases the PawnIO module handle (called at exit; optional).
void shutdown();

} // namespace cfc::pch
