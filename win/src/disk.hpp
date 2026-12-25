// Read-only temperatures of the system's NVMe/SATA drives.
#pragma once

#include <string>
#include <vector>

namespace cfc::disk {

struct DiskTemp {
    int index = 0;        // PhysicalDriveN
    int celsius = 0;
    std::wstring model;   // may be empty
};

// Enumerates every physical drive that reports a temperature. The drive that
// hosts Windows comes first, the rest follow by index. Results are cached for
// cache_ms.
bool read_all(std::vector<DiskTemp>* out, std::string* why, unsigned cache_ms = 5000);
bool unresponsive();

// Drops the cached topology and forces a fresh enumeration on the next call.
// Used after the system resumes from sleep: drives may have been removed,
// re-added or renumbered while suspended, and the old cache must not win.
void invalidate_cache();

} // namespace cfc::disk
