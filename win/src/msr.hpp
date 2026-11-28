// MSR access through PawnIO IntelMSR.driver module.
#pragma once

#include <cstdint>
#include <string>

namespace cfc::msr {

// Opens PawnIO and loads IntelMSR.bin. Must be called before read().
bool init(std::string* err);

// Reads one MSR. Returns false when PawnIO is unavailable or the MSR is rejected.
bool read(std::uint32_t index, std::uint64_t* value);

} // namespace cfc::msr
