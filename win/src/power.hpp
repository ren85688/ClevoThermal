// PCIe link state power management (ASPM) switch for the active Windows power
// plan. Used by the "southbridge / SSD cooling" mode.
#pragma once

#include <string>

namespace cfc::power {

// True when the active plan already has PCIe ASPM set to maximum power savings
// on both AC and battery.
bool pcie_saving_active();

// Enables or disables maximum power savings for PCIe ASPM on the active plan,
// remembering the previous values so turning the mode off restores them.
// Re-applies the plan (switches to another plan and back) so it takes effect.
bool set_pcie_saving(bool on, std::string* why);

} // namespace cfc::power
