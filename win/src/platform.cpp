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

namespace {
// True when any path segment is exactly "." or "..". The \\?\ prefix requires
// a normalized path, so those must stay unprefixed (and "foo..bar" is a normal
// name, not a parent reference).
bool has_dot_component(const std::wstring& w) {
    std::size_t i = 0;
    while (i < w.size()) {
        while (i < w.size() && w[i] == L'\\')
            ++i;
        const std::size_t start = i;
        while (i < w.size() && w[i] != L'\\')
            ++i;
        const std::size_t len = i - start;
        if ((len == 1 && w[start] == L'.') ||
            (len == 2 && w[start] == L'.' && w[start + 1] == L'.'))
            return true;
    }
    return false;
}
} // namespace

std::wstring win_path_utf8(const std::string& utf8_path) {
    std::wstring w = to_utf16(utf8_path);
    for (auto& ch : w) {
        if (ch == L'/')
            ch = L'\\';
    }
    if (w.empty())
        return w;
    // Already prefixed, or has real "." / ".." components
    // (\\?\ requires an absolute normalized path without them).
    if (w.compare(0, 4, L"\\\\?\\") == 0)
        return w;
    if (has_dot_component(w))
        return w;
    if (w.size() >= 2 && w[0] == L'\\' && w[1] == L'\\')
        return L"\\\\?\\UNC\\" + w.substr(2);
    const bool drive_abs = w.size() >= 3 &&
                           ((w[0] >= L'A' && w[0] <= L'Z') || (w[0] >= L'a' && w[0] <= L'z')) &&
                           w[1] == L':' && w[2] == L'\\';
    if (drive_abs)
        return L"\\\\?\\" + w;
    return w;
}

bool file_exists_utf8(const std::string& utf8_path) {
    const DWORD attr = ::GetFileAttributesW(win_path_utf8(utf8_path).c_str());
    return attr != INVALID_FILE_ATTRIBUTES && (attr & FILE_ATTRIBUTE_DIRECTORY) == 0;
}

bool read_file_utf8(const std::string& utf8_path, std::string* out) {
    HANDLE f = ::CreateFileW(win_path_utf8(utf8_path).c_str(), GENERIC_READ,
                             FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                             OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (f == INVALID_HANDLE_VALUE)
        return false;
    LARGE_INTEGER size{};
    if (!::GetFileSizeEx(f, &size) || size.QuadPart < 0 || size.QuadPart > 64ll * 1024 * 1024) {
        ::CloseHandle(f);
        return false;
    }
    std::string data;
    data.resize(static_cast<std::size_t>(size.QuadPart));
    std::size_t done = 0;
    while (done < data.size()) {
        DWORD got = 0;
        const DWORD want = static_cast<DWORD>(
            (data.size() - done) > 0x40000000u ? 0x40000000u : (data.size() - done));
        if (!::ReadFile(f, data.data() + done, want, &got, nullptr) || got == 0) {
            ::CloseHandle(f);
            return false;
        }
        done += got;
    }
    ::CloseHandle(f);
    if (out)
        out->swap(data);
    return true;
}

bool write_file_utf8(const std::string& utf8_path, std::string_view data) {
    HANDLE f = ::CreateFileW(win_path_utf8(utf8_path).c_str(), GENERIC_WRITE, FILE_SHARE_READ,
                             nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (f == INVALID_HANDLE_VALUE)
        return false;
    std::size_t done = 0;
    bool ok = true;
    while (done < data.size()) {
        DWORD wrote = 0;
        const DWORD want = static_cast<DWORD>(
            (data.size() - done) > 0x40000000u ? 0x40000000u : (data.size() - done));
        if (!::WriteFile(f, data.data() + done, want, &wrote, nullptr) || wrote == 0) {
            ok = false;
            break;
        }
        done += wrote;
    }
    if (ok)
        ::FlushFileBuffers(f);
    ::CloseHandle(f);
    return ok;
}

bool remove_file_utf8(const std::string& utf8_path) {
    if (::DeleteFileW(win_path_utf8(utf8_path).c_str()))
        return true;
    return ::GetLastError() == ERROR_FILE_NOT_FOUND;
}

bool move_file_replace_utf8(const std::string& from_utf8, const std::string& to_utf8) {
    return ::MoveFileExW(win_path_utf8(from_utf8).c_str(), win_path_utf8(to_utf8).c_str(),
                         MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH) != FALSE;
}

bool copy_file_utf8(const std::string& from_utf8, const std::string& to_utf8) {
    return ::CopyFileW(win_path_utf8(from_utf8).c_str(), win_path_utf8(to_utf8).c_str(), FALSE) !=
           FALSE;
}

bool is_readonly_file_utf8(const std::string& utf8_path) {
    const DWORD attr = ::GetFileAttributesW(win_path_utf8(utf8_path).c_str());
    return attr != INVALID_FILE_ATTRIBUTES && (attr & FILE_ATTRIBUTE_READONLY) != 0;
}

bool copy_file_new_utf8(const std::string& from_utf8, const std::string& to_utf8) {
    return ::CopyFileW(win_path_utf8(from_utf8).c_str(), win_path_utf8(to_utf8).c_str(), TRUE) !=
           FALSE;
}

std::string path_sibling_utf8(const std::string& file_path, const std::string& sibling_name) {
    const size_t pos = file_path.find_last_of("\\/");
    if (pos == std::string::npos)
        return sibling_name;
    return file_path.substr(0, pos + 1) + sibling_name;
}

} // namespace cfc
