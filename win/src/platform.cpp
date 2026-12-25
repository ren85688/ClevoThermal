#include "platform.hpp"

#include "log.hpp"

#include <shlobj.h>
#include <shellapi.h>

#include <algorithm>
#include <vector>

namespace cfc {
namespace {

bool g_simulation = false;

std::filesystem::path g_data_dir;

// Test-only fault injection for run_process_capture(): a null hook calls the
// real Win32 API. Left all-null in the application.
ProcessCaptureHooks g_capture_hooks;

BOOL capture_terminate(HANDLE process, UINT code) {
    return g_capture_hooks.terminate_process ? g_capture_hooks.terminate_process(process, code)
                                             : ::TerminateProcess(process, code);
}

DWORD capture_wait(HANDLE process, DWORD ms) {
    return g_capture_hooks.wait_for_single_object
               ? g_capture_hooks.wait_for_single_object(process, ms)
               : ::WaitForSingleObject(process, ms);
}

BOOL capture_exit_code(HANDLE process, LPDWORD code) {
    return g_capture_hooks.get_exit_code_process
               ? g_capture_hooks.get_exit_code_process(process, code)
               : ::GetExitCodeProcess(process, code);
}

BOOL capture_peek(HANDLE pipe, LPVOID buffer, DWORD to_read, LPDWORD read, LPDWORD available,
                  LPDWORD left) {
    return g_capture_hooks.peek_named_pipe
               ? g_capture_hooks.peek_named_pipe(pipe, buffer, to_read, read, available, left)
               : ::PeekNamedPipe(pipe, buffer, to_read, read, available, left);
}

BOOL capture_read(HANDLE pipe, LPVOID buffer, DWORD to_read, LPDWORD read_total,
                  LPOVERLAPPED overlapped) {
    return g_capture_hooks.read_file
               ? g_capture_hooks.read_file(pipe, buffer, to_read, read_total, overlapped)
               : ::ReadFile(pipe, buffer, to_read, read_total, overlapped);
}

enum class DrainResult { Continue, Eof, Overflow, Error };

struct ScopedHandle {
    explicit ScopedHandle(HANDLE handle = nullptr) : h(handle) {}
    ~ScopedHandle() { reset(); }
    ScopedHandle(const ScopedHandle&) = delete;
    ScopedHandle& operator=(const ScopedHandle&) = delete;

    void reset(HANDLE next = nullptr) {
        if (h)
            ::CloseHandle(h);
        h = next;
    }
    HANDLE get() const { return h; }
    explicit operator bool() const { return h != nullptr; }

    HANDLE h = nullptr;
};

} // namespace

void set_process_capture_hooks(const ProcessCaptureHooks& hooks) { g_capture_hooks = hooks; }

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

ProcessStatus run_process_capture(const std::wstring& cmdline,
                                  std::chrono::milliseconds timeout,
                                  std::string* output) {
    if (output)
        output->clear();
    using clock = std::chrono::steady_clock;
    const auto start = clock::now();
    const auto budget = timeout.count() > 0 ? timeout : std::chrono::milliseconds(0);
    // Reserve a small exit grace inside the timeout budget: kill at
    // kill_deadline, then reap the child before hard_deadline.
    const long long grace_ms =
        std::min<long long>(200, static_cast<long long>(budget.count() / 4));
    const auto hard_deadline = start + budget;
    const auto kill_deadline = hard_deadline - std::chrono::milliseconds(grace_ms);

    SECURITY_ATTRIBUTES sa{};
    sa.nLength = sizeof(sa);
    sa.bInheritHandle = TRUE;

    HANDLE rd = nullptr;
    HANDLE wr = nullptr;
    if (!::CreatePipe(&rd, &wr, &sa, 64 * 1024))
        return ProcessStatus::Failed;
    ScopedHandle rd_guard(rd);
    ScopedHandle wr_guard(wr);
    ::SetHandleInformation(rd, HANDLE_FLAG_INHERIT, 0);

    // A child with STARTF_USESTDHANDLES needs a real stdin handle; NUL keeps
    // GUI-targeted helpers from touching the parent's console handles.
    HANDLE nul = ::CreateFileW(L"NUL", GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, &sa,
                               OPEN_EXISTING, 0, nullptr);
    if (nul == INVALID_HANDLE_VALUE)
        return ProcessStatus::Failed;
    ScopedHandle nul_guard(nul);

    // Restrict inheritance to the two handles the child actually needs instead
    // of bInheritHandles=TRUE inheriting every inheritable handle in cfc.exe.
    SIZE_T attr_size = 0;
    ::InitializeProcThreadAttributeList(nullptr, 1, 0, &attr_size);
    if (attr_size == 0) {
        errorf("run_process_capture: InitializeProcThreadAttributeList size query failed "
               "(error {})",
               ::GetLastError());
        return ProcessStatus::Failed;
    }
    std::vector<unsigned char> attr_storage(attr_size);
    auto* attr_list = reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(attr_storage.data());
    if (!::InitializeProcThreadAttributeList(attr_list, 1, 0, &attr_size)) {
        errorf("run_process_capture: InitializeProcThreadAttributeList failed (error {})",
               ::GetLastError());
        return ProcessStatus::Failed;
    }
    struct AttrListCleanup {
        LPPROC_THREAD_ATTRIBUTE_LIST list;
        ~AttrListCleanup() { ::DeleteProcThreadAttributeList(list); }
    } attr_cleanup{attr_list};
    HANDLE inherited_handles[2] = {nul, wr};
    if (!::UpdateProcThreadAttribute(attr_list, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST,
                                     inherited_handles, sizeof(inherited_handles), nullptr,
                                     nullptr)) {
        errorf("run_process_capture: UpdateProcThreadAttribute(HANDLE_LIST) failed (error {})",
               ::GetLastError());
        return ProcessStatus::Failed;
    }

    STARTUPINFOEXW si{};
    si.StartupInfo.cb = sizeof(si);
    si.StartupInfo.dwFlags = STARTF_USESTDHANDLES | STARTF_USESHOWWINDOW;
    si.StartupInfo.wShowWindow = SW_HIDE;
    si.StartupInfo.hStdInput = nul;
    si.StartupInfo.hStdOutput = wr;
    si.StartupInfo.hStdError = wr; // merged: diagnostics are captured with stdout
    si.lpAttributeList = attr_list;

    // Kill-on-close job: closing this handle terminates the child (and any
    // descendants kept in the job) even when TerminateProcess failed or the
    // child outlived the exit grace window.
    ScopedHandle job_guard(::CreateJobObjectW(nullptr, nullptr));
    if (!job_guard) {
        errorf("run_process_capture: CreateJobObjectW failed (error {}); continuing without "
               "kill-on-close containment",
               ::GetLastError());
    } else {
        JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits{};
        limits.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
        if (!::SetInformationJobObject(job_guard.get(), JobObjectExtendedLimitInformation, &limits,
                                       sizeof(limits))) {
            errorf("run_process_capture: SetInformationJobObject failed (error {}); continuing "
                   "without kill-on-close containment",
                   ::GetLastError());
            job_guard.reset();
        }
    }

    PROCESS_INFORMATION pi{};
    std::wstring cmd = cmdline; // CreateProcessW may modify the buffer
    const BOOL created = ::CreateProcessW(
        nullptr, cmd.data(), nullptr, nullptr, TRUE,
        EXTENDED_STARTUPINFO_PRESENT | CREATE_NO_WINDOW | CREATE_SUSPENDED, nullptr, nullptr,
        &si.StartupInfo, &pi);
    const DWORD create_error = created ? 0 : ::GetLastError();
    wr_guard.reset();
    nul_guard.reset();
    if (!created) {
        errorf("run_process_capture: CreateProcessW failed (error {})", create_error);
        return ProcessStatus::Failed;
    }
    ScopedHandle thread_guard(pi.hThread);
    ScopedHandle process_guard(pi.hProcess);

    if (job_guard) {
        if (!::AssignProcessToJobObject(job_guard.get(), pi.hProcess)) {
            const DWORD assign_error = ::GetLastError();
            errorf("run_process_capture: AssignProcessToJobObject failed (error {}); continuing "
                   "without kill-on-close containment",
                   assign_error);
            job_guard.reset();
        }
    }
    // Test hook: runs after process creation while the child is still
    // suspended, so handle inheritance scope can be observed deterministically.
    if (g_capture_hooks.process_created)
        g_capture_hooks.process_created(pi.hProcess);
    if (::ResumeThread(pi.hThread) == static_cast<DWORD>(-1)) {
        const DWORD resume_error = ::GetLastError();
        errorf("run_process_capture: ResumeThread failed (error {}); terminating child",
               resume_error);
        capture_terminate(pi.hProcess, 1);
        // Closing the job kills the suspended child even if TerminateProcess
        // was denied; the short wait lets the kernel finish that cleanup.
        job_guard.reset();
        capture_wait(pi.hProcess, 100);
        return ProcessStatus::Failed;
    }

    std::string raw;
    raw.reserve(4096);
    char buf[4096];
    constexpr std::size_t kMaxCaptureBytes = 1024 * 1024;
    bool capture_ok = true;
    bool pipe_eof = false;
    DWORD pipe_error = 0;
    const auto drain_available = [&]() -> DrainResult {
        for (;;) {
            DWORD available = 0;
            if (!capture_peek(rd, nullptr, 0, nullptr, &available, nullptr)) {
                const DWORD err = ::GetLastError();
                if (err == ERROR_BROKEN_PIPE)
                    return DrainResult::Eof;
                pipe_error = err;
                return DrainResult::Error;
            }
            if (available == 0)
                return DrainResult::Continue;
            const DWORD want =
                available < sizeof(buf) ? available : static_cast<DWORD>(sizeof(buf));
            DWORD got = 0;
            if (!capture_read(rd, buf, want, &got, nullptr)) {
                const DWORD err = ::GetLastError();
                if (err == ERROR_BROKEN_PIPE)
                    return DrainResult::Eof;
                pipe_error = err;
                return DrainResult::Error;
            }
            if (got == 0) {
                // A zero-byte successful read is not pipe EOF (it can follow a
                // zero-byte write); treat it as a real capture failure.
                pipe_error = ERROR_NO_DATA;
                return DrainResult::Error;
            }
            if (got > want) {
                pipe_error = ERROR_INVALID_DATA;
                return DrainResult::Error;
            }
            if (raw.size() + got > kMaxCaptureBytes)
                return DrainResult::Overflow;
            raw.append(buf, got);
        }
    };
    const auto drain_into_capture = [&]() -> bool {
        if (pipe_eof)
            return true;
        switch (drain_available()) {
        case DrainResult::Continue:
            return true;
        case DrainResult::Eof:
            pipe_eof = true;
            return true;
        case DrainResult::Overflow:
            capture_ok = false;
            return false;
        case DrainResult::Error:
            capture_ok = false;
            errorf("run_process_capture: pipe read failed (winerr {}); capture marked failed",
                   pipe_error);
            return false;
        }
        return false;
    };

    // Drain stdout/stderr while the child runs. Waiting for exit first can
    // deadlock when the child fills the pipe and blocks on its next write.
    bool timed_out = false;
    bool process_exited = false;
    bool wait_failed = false;
    DWORD last_reap_error = 0;
    for (;;) {
        if (!drain_into_capture())
            break;
        const DWORD wait = capture_wait(pi.hProcess, 0);
        if (wait == WAIT_OBJECT_0) {
            process_exited = true;
            break;
        }
        if (wait == WAIT_FAILED) {
            capture_ok = false;
            wait_failed = true;
            last_reap_error = ::GetLastError();
            break;
        }
        // WAIT_TIMEOUT (or WAIT_ABANDONED, which a process handle never
        // returns): the child is still running, wait in short slices.
        const auto now = clock::now();
        if (now >= kill_deadline) {
            timed_out = true;
            break;
        }
        const auto remaining =
            std::chrono::duration_cast<std::chrono::milliseconds>(kill_deadline - now).count();
        const DWORD slice = capture_wait(
            pi.hProcess, static_cast<DWORD>(std::clamp<long long>(remaining, 1, 10)));
        if (slice == WAIT_OBJECT_0) {
            process_exited = true;
            break;
        }
        if (slice == WAIT_FAILED) {
            capture_ok = false;
            wait_failed = true;
            last_reap_error = ::GetLastError();
            break;
        }
    }
    if (process_exited && capture_ok)
        capture_ok = drain_into_capture();
    rd_guard.reset();

    if (wait_failed)
        errorf("run_process_capture: WaitForSingleObject failed while polling child (error {}); "
               "terminating child",
               last_reap_error);

    if (!process_exited) {
        // The child is still running: the timeout deadline passed, the output
        // cap was hit, the pipe failed, or the wait itself failed. Terminate it,
        // then require a positive WAIT_OBJECT_0 confirmation before reading the
        // exit code.
        if (!capture_terminate(pi.hProcess, 1)) {
            last_reap_error = ::GetLastError();
            errorf("run_process_capture: TerminateProcess failed (error {}); waiting for the "
                   "child to exit",
                   last_reap_error);
        }
        // TerminateProcess is asynchronous: wait for exit inside the reserved
        // grace window, never past the hard deadline. WAIT_TIMEOUT/WAIT_FAILED
        // leave the exit unconfirmed; that must be reported as an error rather
        // than a normal Timeout/Failed result.
        const auto now = clock::now();
        const auto left =
            std::chrono::duration_cast<std::chrono::milliseconds>(hard_deadline - now).count();
        const long long wait_ms = std::min<long long>(std::max<long long>(left, 0), grace_ms);
        const DWORD wait = capture_wait(pi.hProcess, static_cast<DWORD>(wait_ms));
        if (wait == WAIT_OBJECT_0) {
            process_exited = true;
        } else if (wait == WAIT_FAILED) {
            last_reap_error = ::GetLastError();
            errorf("run_process_capture: WaitForSingleObject failed while reaping child "
                   "(error {}); child exit unconfirmed",
                   last_reap_error);
        }
        // WAIT_TIMEOUT: still running at the deadline, exit unconfirmed.
    }

    if (!process_exited) {
        errorf("run_process_capture: child exit could not be confirmed after termination; "
               "returning ReapFailed (last error {}; kill-on-close job {})",
               last_reap_error, job_guard ? "active" : "unavailable");
        if (output)
            *output = std::move(raw);
        return ProcessStatus::ReapFailed;
    }

    // Only a confirmed exit is allowed to yield an exit code.
    DWORD code = 0;
    if (!capture_exit_code(pi.hProcess, &code)) {
        last_reap_error = ::GetLastError();
        errorf("run_process_capture: GetExitCodeProcess failed after confirmed exit (error {}); "
               "returning ReapFailed",
               last_reap_error);
        if (output)
            *output = std::move(raw);
        return ProcessStatus::ReapFailed;
    }
    if (output)
        *output = std::move(raw);
    if (timed_out)
        return ProcessStatus::Timeout;
    if (!capture_ok || code != 0)
        return ProcessStatus::Failed;
    return ProcessStatus::Ok;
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
