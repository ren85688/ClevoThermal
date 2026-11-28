#include "power.hpp"

#include "log.hpp"

#include <windows.h>
#include <powrprof.h>

#include <cstring>

namespace cfc::power {
namespace {

const GUID kSubgroupPciExpress = {0x501a4d13,
                                  0x42af,
                                  0x4429,
                                  {0x9f, 0xd1, 0xa8, 0x21, 0x8c, 0x26, 0x8e, 0x20}};
const GUID kSettingLinkStatePower = {0xee12f906,
                                     0xd277,
                                     0x404b,
                                     {0xb6, 0xda, 0xe5, 0xfa, 0x1a, 0x57, 0x6d, 0xf5}};
constexpr DWORD kMaxPowerSavings = 2;
constexpr DWORD kOff = 0;

struct Saved {
    bool valid = false;
    DWORD ac = kOff;
    DWORD dc = kOff;
};
Saved g_saved;

GUID* active_scheme() {
    GUID* scheme = nullptr;
    if (::PowerGetActiveScheme(nullptr, &scheme) != ERROR_SUCCESS)
        return nullptr;
    return scheme;
}

bool read_index(const GUID& scheme, bool ac, DWORD* value) {
    const DWORD rc = ac ? ::PowerReadACValueIndex(nullptr, &scheme, &kSubgroupPciExpress,
                                                  &kSettingLinkStatePower, value)
                        : ::PowerReadDCValueIndex(nullptr, &scheme, &kSubgroupPciExpress,
                                                  &kSettingLinkStatePower, value);
    return rc == ERROR_SUCCESS;
}

bool write_index(const GUID& scheme, bool ac, DWORD value) {
    const DWORD rc = ac ? ::PowerWriteACValueIndex(nullptr, &scheme, &kSubgroupPciExpress,
                                                   &kSettingLinkStatePower, value)
                        : ::PowerWriteDCValueIndex(nullptr, &scheme, &kSubgroupPciExpress,
                                                   &kSettingLinkStatePower, value);
    return rc == ERROR_SUCCESS;
}

// Re-activating the plan the user is already running makes Windows re-read its
// indexes. Unlike switching to another plan and back, this never activates a
// different plan, so only the current one is touched.
bool reapply(const GUID& scheme, std::string* why) {
    const DWORD rc = ::PowerSetActiveScheme(nullptr, &scheme);
    ::Sleep(150);
    if (rc != ERROR_SUCCESS) {
        if (why)
            *why = "无法重新应用当前电源计划（错误 " + std::to_string(rc) + "）";
        return false;
    }
    return true;
}

} // namespace

bool pcie_saving_active() {
    GUID* scheme = active_scheme();
    if (!scheme)
        return false;
    DWORD ac = 0;
    DWORD dc = 0;
    const bool ok = read_index(*scheme, true, &ac) && read_index(*scheme, false, &dc);
    ::LocalFree(scheme);
    return ok && ac == kMaxPowerSavings && dc == kMaxPowerSavings;
}

bool set_pcie_saving(bool on, std::string* why) {
    GUID* scheme = active_scheme();
    if (!scheme) {
        if (why)
            *why = "无法读取当前电源计划";
        return false;
    }

    DWORD ac = 0;
    DWORD dc = 0;
    if (!read_index(*scheme, true, &ac) || !read_index(*scheme, false, &dc)) {
        ::LocalFree(scheme);
        if (why)
            *why = "无法读取 PCIe 电源设置";
        return false;
    }

    if (on && !g_saved.valid) {
        g_saved.valid = true;
        g_saved.ac = ac;
        g_saved.dc = dc;
    }

    const DWORD target_ac = on ? kMaxPowerSavings : (g_saved.valid ? g_saved.ac : kOff);
    const DWORD target_dc = on ? kMaxPowerSavings : (g_saved.valid ? g_saved.dc : kOff);

    const bool wrote = write_index(*scheme, true, target_ac) && write_index(*scheme, false, target_dc);
    if (!wrote) {
        ::LocalFree(scheme);
        if (why)
            *why = "无法写入 PCIe 电源设置";
        return false;
    }
    if (!reapply(*scheme, why)) {
        ::LocalFree(scheme);
        return false;
    }
    ::LocalFree(scheme);

    if (!on)
        g_saved.valid = false;
    logf("PCIe ASPM set to {} ({} / {})", on ? "max power savings" : "restored", target_ac,
         target_dc);
    return true;
}

} // namespace cfc::power
