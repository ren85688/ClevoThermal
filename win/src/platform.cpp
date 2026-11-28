#include "platform.hpp"

#include <shlobj.h>
#include <shellapi.h>

#include <vector>

namespace cfc {
namespace {

bool g_simulation = false;

std::filesystem::path g_data_dir;

} // namespace

std::filesystem::path exe_dir() {
    std::vector<wchar_t> buf(MAX_PATH);
    for (;;) {
        const DWORD n = ::GetModuleFileNameW(nullptr, buf.data(), static_cast<DWORD>(buf.size()));
        if (n == 0)
            return std::filesystem::current_path();
        if (n < buf.size()) {
            std::filesystem::path p(buf.data(), buf.data() + n);
            return p.parent_path();
        }
        buf.resize(buf.size() * 2);
    }
}

bool is_admin() {
    BOOL admin = FALSE;
    SID_IDENTIFIER_AUTHORITY nt = SECURITY_NT_AUTHORITY;
    PSID group = nullptr;
    if (::AllocateAndInitializeSid(&nt, 2, SECURITY_BUILTIN_DOMAIN_RID, DOMAIN_ALIAS_RID_ADMINS, 0,
                                   0, 0, 0, 0, 0, &group)) {
        ::CheckTokenMembership(nullptr, group, &admin);
        ::FreeSid(group);
    }
    return admin != FALSE;
}

bool simulation_mode() { return g_simulation; }
void set_simulation_mode(bool on) { g_simulation = on; }

std::string to_utf8(const std::wstring& w) {
    if (w.empty())
        return {};
    const int n = ::WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), nullptr, 0,
                                       nullptr, nullptr);
    std::string out(static_cast<std::size_t>(n), '\0');
    ::WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), out.data(), n, nullptr,
                          nullptr);
    return out;
}

std::wstring to_utf16(const std::string& s) {
    if (s.empty())
        return {};
    const int n = ::MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
    std::wstring out(static_cast<std::size_t>(n), L'\0');
    ::MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), out.data(), n);
    return out;
}

bool relaunch_elevated() {
    wchar_t exe[MAX_PATH * 4]{};
    if (::GetModuleFileNameW(nullptr, exe, static_cast<DWORD>(std::size(exe))) == 0)
        return false;

    std::wstring args = ::GetCommandLineW();
    // Drop argv[0] (quoted or not) so the elevated copy gets the same switches.
    if (!args.empty() && args.front() == L'"') {
        const auto close = args.find(L'"', 1);
        if (close != std::wstring::npos)
            args.erase(0, close + 1);
    } else {
        const auto sp = args.find(L' ');
        args.erase(0, sp == std::wstring::npos ? args.size() : sp);
    }

    SHELLEXECUTEINFOW sei{};
    sei.cbSize = sizeof(sei);
    sei.fMask = SEE_MASK_NOCLOSEPROCESS;
    sei.lpVerb = L"runas";
    sei.lpFile = exe;
    sei.lpParameters = args.empty() ? nullptr : args.c_str();
    sei.nShow = SW_SHOWNORMAL;
    if (!::ShellExecuteExW(&sei))
        return false;
    if (sei.hProcess)
        ::CloseHandle(sei.hProcess);
    return true;
}

bool dir_writable(const std::filesystem::path& dir) {
    std::error_code ec;
    const auto probe = dir / L".cfc_write_test";
    std::FILE* f = _wfopen(probe.c_str(), L"wb");
    if (!f)
        return false;
    std::fclose(f);
    std::filesystem::remove(probe, ec);
    return true;
}

std::filesystem::path data_dir() {
    if (!g_data_dir.empty())
        return g_data_dir;

    std::error_code ec;
    // Probe rather than assume: Program Files is read-only for a normal user, and
    // the log must never be the reason the app refuses to start.
    const auto dir = exe_dir();
    if (dir_writable(dir)) {
        g_data_dir = dir;
        return g_data_dir;
    }

    wchar_t* local = nullptr;
    if (SUCCEEDED(::SHGetKnownFolderPath(FOLDERID_LocalAppData, 0, nullptr, &local)) && local) {
        g_data_dir = std::filesystem::path(local) / L"ClevoFanControl";
        ::CoTaskMemFree(local);
    } else {
        g_data_dir = std::filesystem::temp_directory_path(ec);
    }
    std::filesystem::create_directories(g_data_dir, ec);
    return g_data_dir;
}

} // namespace cfc
