#include "power.hpp"

#include "log.hpp"
#include "platform.hpp"
#include "power_backup.hpp"

#include <windows.h>
#include <objbase.h>
#include <powrprof.h>

#include <algorithm>
#include <string>
#include <vector>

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

// Originals are persisted here (one entry per power plan touched) so a restart
// while saving is enabled can still restore what was overwritten.
std::string backup_path() { return to_utf8(data_dir() / L"power_aspm_backup.toml"); }

GUID* active_scheme() {
    GUID* scheme = nullptr;
    if (::PowerGetActiveScheme(nullptr, &scheme) != ERROR_SUCCESS)
        return nullptr;
    return scheme;
}

std::string guid_to_text(const GUID& g) {
    wchar_t buf[64] = {};
    if (::StringFromGUID2(g, buf, 64) <= 0)
        return {};
    std::wstring text(buf);
    if (text.size() >= 2 && text.front() == L'{' && text.back() == L'}')
        text = text.substr(1, text.size() - 2);
    return to_utf8(text);
}

bool text_to_guid(const std::string& text, GUID* out) {
    if (text.empty() || text.size() > 64)
        return false;
    const std::wstring wide = L"{" + to_utf16(text) + L"}";
    return ::CLSIDFromString(wide.c_str(), out) == S_OK;
}

bool read_index(const GUID& scheme, bool ac, DWORD* value) {
    const DWORD rc = ac ? ::PowerReadACValueIndex(nullptr, &scheme, &kSubgroupPciExpress,
                                                  &kSettingLinkStatePower, value)
                        : ::PowerReadDCValueIndex(nullptr, &scheme, &kSubgroupPciExpress,
                                                  &kSettingLinkStatePower, value);
    return rc == ERROR_SUCCESS;
}

// False only when Windows reports that the plan (or its setting) no longer
// exists; other errors keep the backup entry for a later retry.
bool scheme_exists(const GUID& scheme) {
    DWORD value = 0;
    const DWORD rc = ::PowerReadACValueIndex(nullptr, &scheme, &kSubgroupPciExpress,
                                             &kSettingLinkStatePower, &value);
    if (rc == ERROR_SUCCESS)
        return true;
    return rc != ERROR_FILE_NOT_FOUND && rc != ERROR_PATH_NOT_FOUND;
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
    // Recheck immediately before applying. A stale snapshot of the active plan
    // must never deliberately switch the user back to a different plan.
    GUID* current = active_scheme();
    if (!current) {
        if (why)
            *why = "无法重新确认当前电源计划";
        return false;
    }
    const bool same = ::IsEqualGUID(*current, scheme) != FALSE;
    ::LocalFree(current);
    if (!same)
        return true; // indexes are saved, plan is currently inactive
    const DWORD rc = ::PowerSetActiveScheme(nullptr, &scheme);
    ::Sleep(150);
    if (rc != ERROR_SUCCESS) {
        if (why)
            *why = "无法重新应用当前电源计划（错误 " + std::to_string(rc) + "）";
        return false;
    }
    return true;
}

std::vector<PowerBackupEntry> load_backup() {
    std::vector<PowerBackupEntry> entries;
    std::string text;
    if (!read_file_utf8(backup_path(), &text))
        return entries;
    if (!parse_power_backup(text, &entries))
        log("电源计划原值备份文件包含无效条目，已忽略无法解析的部分");
    return entries;
}

bool save_backup(const std::vector<PowerBackupEntry>& entries) {
    if (entries.empty())
        return remove_file_utf8(backup_path());
    const std::string path = backup_path();
    const std::string tmp = path + ".tmp";
    if (!write_file_utf8(tmp, format_power_backup(entries)))
        return false;
    if (!move_file_replace_utf8(tmp, path)) {
        remove_file_utf8(tmp);
        return false;
    }
    return true;
}

// Writes AC and DC indexes together; if either write or the re-apply fails the
// previous values are put back so the plan is never left half-changed. Only the
// currently active plan is re-activated: PowerSetActiveScheme on a plan that is
// not active would switch the user's active power plan.
bool apply_pair(const GUID& scheme, DWORD ac, DWORD dc, std::string* why) {
    DWORD prev_ac = 0;
    DWORD prev_dc = 0;
    if (!read_index(scheme, true, &prev_ac) || !read_index(scheme, false, &prev_dc)) {
        if (why)
            *why = "无法读取 PCIe 电源设置";
        return false;
    }
    const bool wrote_ac = write_index(scheme, true, ac);
    const bool wrote_dc = wrote_ac && write_index(scheme, false, dc);
    const auto matches = [&](DWORD expected_ac, DWORD expected_dc) {
        DWORD actual_ac = 0, actual_dc = 0;
        return read_index(scheme, true, &actual_ac) &&
               read_index(scheme, false, &actual_dc) &&
               actual_ac == expected_ac && actual_dc == expected_dc;
    };
    if (wrote_ac && wrote_dc && reapply(scheme, why) && matches(ac, dc))
        return true;

    // A failed write may have partially taken effect. Attempt both originals,
    // verify the saved values, and never claim the rollback succeeded if any
    // step failed. The caller retains the persisted backup for another attempt.
    const bool restored_ac = write_index(scheme, true, prev_ac);
    const bool restored_dc = write_index(scheme, false, prev_dc);
    const bool reapplied = reapply(scheme, nullptr);
    const bool verified = matches(prev_ac, prev_dc);
    if (why && why->empty())
        *why = "无法写入或验证 PCIe 电源设置";
    if (!restored_ac || !restored_dc || !reapplied || !verified) {
        if (why)
            *why += "；回滚未确认，请检查电源计划；原始备份已保留";
        errorf("PCIe ASPM rollback failed or could not be verified (AC {}, DC {}, reapply {}, readback {})",
               restored_ac, restored_dc, reapplied, verified);
    }
    return false;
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
    GUID* active = active_scheme();
    if (!active) {
        if (why)
            *why = "无法读取当前电源计划";
        return false;
    }
    const GUID active_guid = *active;
    ::LocalFree(active);

    if (on) {
        std::vector<PowerBackupEntry> entries = load_backup();
        const std::string active_text = guid_to_text(active_guid);
        const bool known = !entries.empty() && std::any_of(
            entries.begin(), entries.end(),
            [&](const PowerBackupEntry& e) { return e.scheme == active_text; });
        if (!known) {
            DWORD ac = 0;
            DWORD dc = 0;
            if (!read_index(active_guid, true, &ac) || !read_index(active_guid, false, &dc)) {
                if (why)
                    *why = "无法读取 PCIe 电源设置";
                return false;
            }
            if (ac == kMaxPowerSavings && dc == kMaxPowerSavings) {
                // Already at max savings. Record 2/2 as the plan's "original"
                // value anyway so turning the switch back off restores 2/2
                // through the normal backup path instead of falling into the
                // legacy branch (which would force 0/0 and destroy the user's
                // original setting).
                entries.push_back(PowerBackupEntry{active_text, ac, dc});
                if (!save_backup(entries)) {
                    if (why)
                        *why = "无法保存原 PCIe 电源设置备份";
                    return false;
                }
                log("PCIe ASPM 已是最大节能，已记录原值 2/2");
                return true;
            }
            entries.push_back(PowerBackupEntry{active_text, ac, dc});
            // Persist the originals *before* touching the plan: if the file
            // cannot be written, nothing is changed and nothing is forgotten.
            if (!save_backup(entries)) {
                if (why)
                    *why = "无法保存原 PCIe 电源设置备份";
                return false;
            }
        }
        if (!apply_pair(active_guid, kMaxPowerSavings, kMaxPowerSavings, why))
            return false; // backup file stays for a later restore attempt
        logf("PCIe ASPM set to max power savings (AC/DC {})", kMaxPowerSavings);
        return true;
    }

    // Turning saving off: restore every plan whose originals were recorded.
    std::vector<PowerBackupEntry> entries = load_backup();
    if (entries.empty()) {
        // No backup is available (e.g. first run after upgrading from a build
        // that kept originals only in memory). Without knowing the original
        // value, writing 0/0 would aggressively disable power saving on a plan
        // that may have been 2/2 originally. Keep the current setting and tell
        // the user instead of guessing.
        log("no PCIe ASPM backup is available; keeping the current power-plan settings unchanged");
        if (why)
            *why = "没有原始 PCIe 电源设置备份，已保持当前设置不变";
        return false;
    }

    std::vector<PowerBackupEntry> remaining;
    bool ok = true;
    for (const auto& e : entries) {
        GUID scheme{};
        if (!text_to_guid(e.scheme, &scheme)) {
            logf("电源计划备份中的 GUID \"{}\" 无效，已忽略", e.scheme);
            continue;
        }
        if (!scheme_exists(scheme)) {
            logf("电源计划 {} 已不存在，跳过恢复", e.scheme);
            continue;
        }
        std::string err;
        if (!apply_pair(scheme, e.ac, e.dc, &err)) {
            ok = false;
            remaining.push_back(e); // keep so the next attempt can retry
            if (why && why->empty())
                *why = err.empty() ? "无法恢复 PCIe 电源设置" : err;
        }
    }
    if (ok) {
        // If deletion fails, a later enable might reuse stale originals.
        if (!save_backup({})) {
            if (why)
                *why = "原 PCIe 设置已恢复，但无法删除旧备份；请先处理备份文件";
            return false;
        }
        logf("PCIe ASPM restored for {} power plan(s)", entries.size());
    } else if (!remaining.empty()) {
        if (!save_backup(remaining) && why)
            *why += "；无法保存剩余备份，保留原备份";
    }
    return ok;
}

} // namespace cfc::power
