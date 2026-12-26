// ClevoFanControl for Windows: tray application with a status window.
//
// The control law lives in control.cpp (ported from the Linux daemon); this file
// is presentation only: it starts/stops the Engine, draws two fan cards and
// keeps the tray icon in sync.

#define SECURITY_WIN32 // required by <secext.h> (GetUserNameExW)

#include "config.hpp"
#include "control_law.hpp"
#include "curve.hpp"
#include "curve_ui.hpp"
#include "disk.hpp"
#include "display_sensors.hpp"
#include "engine.hpp"
#include "log.hpp"
#include "pch.hpp"
#include "platform.hpp"
#include "power.hpp"
#include "screenshot.hpp"
#include "ui_retry.hpp"

#include <windows.h>
#include <commctrl.h>
#include <windowsx.h>
#include <secext.h>
#include <shellapi.h>
#include <uxtheme.h>

#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdio>
#include <cwchar>
#include <deque>
#include <filesystem>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <stop_token>
#include <string>
#include <thread>
#include <vector>
#include <cwctype>

namespace {

constexpr wchar_t kClassName[] = L"CfcMainWnd";
constexpr wchar_t kSimClassName[] = L"CfcMainWndSim";
constexpr wchar_t kAppName[] = L"Clevo 风扇控制";
constexpr wchar_t kAppVersion[] = L"2.9.6";
constexpr wchar_t kTaskName[] = L"ClevoFanControl";
// Global\ makes the lock span logon sessions (RDP / fast user switching), so two
// sessions cannot both drive the same physical EC. If a standard-user token
// cannot create a Global object, fall back to the session-local name.
constexpr wchar_t kMutexName[] = L"Global\\ClevoFanControl.Win.3";
constexpr wchar_t kMutexNameLocal[] = L"ClevoFanControl.Win.3";
constexpr wchar_t kSimMutexName[] = L"Global\\ClevoFanControl.Win.3.Sim";
constexpr wchar_t kSimMutexNameLocal[] = L"ClevoFanControl.Win.3.Sim";

constexpr UINT WM_TRAY = WM_APP + 1;
constexpr UINT WM_START_ENGINE = WM_APP + 2;
constexpr UINT WM_SHOW_WINDOW = WM_APP + 3;
constexpr UINT WM_SCREENSHOT = WM_APP + 4;
constexpr UINT WM_CURVE_UPDATED = WM_APP + 5;
constexpr UINT WM_ENGINE_DONE = WM_APP + 6;
constexpr UINT WM_AUX_DONE = WM_APP + 7;

// Control IDs.
constexpr int ID_PAUSE = 1001;
constexpr int ID_RELOAD = 1002;
constexpr int ID_OPEN = 1003;
constexpr int ID_EXIT = 1004;
constexpr int ID_AUTOSTART = 1005;
constexpr int ID_CURVE = 1006;
constexpr int ID_TRAY_SHOW = 2001;
constexpr int ID_TRAY_PAUSE = 2002;
constexpr int ID_TRAY_AUTOSTART = 2003;
constexpr int ID_TRAY_RELOAD = 2004;
constexpr int ID_TRAY_EXIT = 2005;
constexpr int ID_TRAY_COMPACT = 2006;
constexpr int ID_TRAY_SHOT = 2007;
constexpr int ID_BACKEND_WMI = 2008;
constexpr int ID_BACKEND_PAWNIO = 2009;
constexpr int ID_TEMP_WMI = 2010;
constexpr int ID_TEMP_PAWNIO = 2011;
constexpr int ID_TRAY_PCIE = 2012;
constexpr int ID_PCIE_TOGGLE = 2013;
constexpr int ID_TEMP_SENSORS = 2014;

// Palette.
constexpr COLORREF kBg = RGB(246, 247, 249);
constexpr COLORREF kCard = RGB(255, 255, 255);
constexpr COLORREF kBorder = RGB(223, 227, 232);
constexpr COLORREF kText = RGB(31, 35, 40);
constexpr COLORREF kMuted = RGB(106, 115, 125);
constexpr COLORREF kAccent = RGB(15, 108, 189);
constexpr COLORREF kGreen = RGB(26, 127, 55);
constexpr COLORREF kRed = RGB(198, 40, 40);
constexpr COLORREF kOrange = RGB(217, 119, 6);
constexpr COLORREF kTrack = RGB(233, 236, 240);

HINSTANCE g_inst = nullptr;
HICON g_icon = nullptr;
HFONT g_font_title = nullptr;
HFONT g_font_sub = nullptr;
HFONT g_font_card = nullptr;
HFONT g_font_temp = nullptr;
HFONT g_font_temp_small = nullptr;
HFONT g_font_body = nullptr;
HFONT g_font_small = nullptr;

cfc::Engine g_engine;
bool g_paused = false;
bool g_error = false;
bool g_starting = true;
bool g_tray_added = false;
int g_tray_attempts = 0;
bool g_balloon_shown = false;
bool g_autostart = false;
bool g_show_rpm = true;   // RPM row visible and read from the EC
bool g_show_power = true; // power row visible and read from RAPL
UINT g_taskbar_created = 0;
HWND g_main_window = nullptr;
HHOOK g_kbd_hook = nullptr;
std::wstring g_error_text;
std::wstring g_notice_text;
std::wstring g_config_path;
std::wstring g_curve_path;
std::wstring g_machine;
std::wstring g_exe_path;
float g_scale = 1.0f;
bool g_show_pch = true;
bool g_show_disk = true;
std::unique_ptr<cfc::DisplaySensors> g_display;
RECT g_auto_rect{};
RECT g_pcie_rect{};
RECT g_assist_rect{};
RECT g_force_rect{};
bool g_fan_assist_enabled = false;
bool g_force_cooling_enabled = false;
bool g_force_cooling_persist_pending = false;
ULONGLONG g_force_cooling_retry_at = 0;
int g_force_cooling_retry_count = 0;
// Set when Force Cooling auto-finished and its persisted switch has not yet
// been confirmed off; prevents a modal curve editor's stale copy from re-arming.
bool g_force_cooling_finished_latch = false;
bool g_curve_editor_open = false;
bool g_autostart_busy = false;
bool g_pcie_busy = false;
bool g_pcie_wanted = false;
bool g_pcie_restore_scheduled = false;
HWND g_tooltip = nullptr;

// ---- background helper worker ---------------------------------------------
// schtasks.exe queries/updates and power-plan changes can block for seconds or
// more. They run on this single worker (FIFO), and the result is posted back as
// a heap-allocated AuxResult that the UI thread deletes in WM_AUX_DONE.

enum class AuxKind { AutostartQuery, AutostartSet, PcieSet };
enum class TaskState { NotFound, Exists, Error };
struct AuxResult {
    AuxKind kind = AuxKind::AutostartQuery;
    bool ok = false;
    bool on = false;
    TaskState query_state = TaskState::Error;
    bool config_ok = true;
    bool from_toggle = false;
    int pcie_phase = 0;
    std::string why;
};

std::mutex g_aux_mu;
std::condition_variable g_aux_cv;
std::jthread g_aux_worker;
std::deque<std::function<void()>> g_aux_queue;
std::atomic<HWND> g_aux_hwnd{nullptr};

void aux_worker_loop(std::stop_token stop) {
    for (;;) {
        std::function<void()> task;
        {
            std::unique_lock lock(g_aux_mu);
            g_aux_cv.wait(lock, [&] { return stop.stop_requested() || !g_aux_queue.empty(); });
            if (stop.stop_requested())
                return;
            task = std::move(g_aux_queue.front());
            g_aux_queue.pop_front();
        }
        task();
    }
}

void ensure_aux_worker() {
    if (!g_aux_worker.joinable())
        g_aux_worker = std::jthread(aux_worker_loop);
}

void post_aux_result(AuxResult* r) {
    HWND h = g_aux_hwnd.load();
    if (!h || !::PostMessageW(h, WM_AUX_DONE, 0, reinterpret_cast<LPARAM>(r)))
        delete r;
}

void queue_aux_task(std::function<void()> task) {
    ensure_aux_worker();
    {
        std::lock_guard lock(g_aux_mu);
        g_aux_queue.push_back(std::move(task));
    }
    g_aux_cv.notify_one();
}

void stop_aux_worker() {
    if (!g_aux_worker.joinable())
        return;
    {
        std::lock_guard lock(g_aux_mu);
        g_aux_worker.request_stop();
        g_aux_queue.clear();
    }
    g_aux_cv.notify_all();
    g_aux_worker.join();
}

// Curves/policy hot updates run off the UI thread because stopping a sampler
// may have to wait for a blocking nvidia-smi query. Only the newest queued
// settings are applied; the UI paints optimistically and reverts if rejected.
struct PendingCurveUpdate {
    cfc::Curves curves;
    bool rearm_force_cooling = false;
};
std::mutex g_curve_update_mu;
std::condition_variable g_curve_update_cv;
std::jthread g_curve_update_worker;
std::atomic<HWND> g_curve_notify_window{nullptr};
std::optional<PendingCurveUpdate> g_curve_update_request;
std::uint64_t g_curve_update_request_gen = 0;
std::uint64_t g_curve_update_done_gen = 0;
bool g_curve_update_busy = false;
bool g_curve_update_result_ready = false;
bool g_curve_update_result_ok = true;
std::string g_curve_update_result_error;
std::atomic<bool> g_curve_worker_available{false};

// Engine start()/stop() can block for seconds (EC hand-back, sensor timeout,
// nvidia-smi), so the UI thread only queues a command for this worker and gets
// WM_ENGINE_DONE back. Commands run strictly in order; at most one is
// outstanding (g_engine_busy) so the UI state machine stays single-flight.
enum class EngineCommand { Start, Stop };
struct EngineResult {
    EngineCommand cmd = EngineCommand::Start;
    bool ok = false;
    std::string error;
    bool auto_failed = false;
    bool auto_unconfirmed = false;
};
std::mutex g_engine_mu;
std::condition_variable g_engine_cv;
std::jthread g_engine_worker;
std::deque<EngineCommand> g_engine_queue;
std::optional<EngineResult> g_engine_result;
bool g_engine_busy = false;   // UI thread: command queued or executing
bool g_stopping = false;      // UI thread: stop phase for status/button
bool g_stop_for_fault = false;
bool g_curve_settings_during_op = false;
bool g_reload_after_op = false;
std::wstring g_fault_source_text;
bool g_fault_recoverable = false;

// Automatic re-takeover after a recoverable EC fault. Once the engine stopped
// for the fault and confirmed the hand-back to EC auto, the normal Start path
// is retried with backoff. A fresh Start builds a new backend, so a WMI verify
// latch clears immediately and a WMI session timeout latch clears as soon as
// its stuck native call has returned (try_recover_session()).
constexpr UINT kAutoRetryTimerId = 5;
constexpr int kAutoRetryMaxAttempts = 5;
constexpr int kAutoRetryDelaysMs[kAutoRetryMaxAttempts] = {3000, 6000, 12000, 30000, 30000};
constexpr int kAutoRetryStableTicks = 60; // 1 s UI ticks with a healthy engine
int g_auto_retry_attempt = 0;      // retries started since the last stable run
bool g_auto_retry_waiting = false; // backoff timer armed
int g_auto_retry_delay_ms = 0;
int g_auto_retry_stable_ticks = 0;
bool g_notice_is_auto_retry = false;
std::wstring g_auto_retry_reason;
std::wstring g_auto_retry_last_error;
// Set once at the start of shutdown_app(): no new automatic retry or engine
// command may be started, and late completions are ignored.
bool g_shutting_down = false;

cfc::ui_retry::State ui_retry_state() {
    cfc::ui_retry::State s;
    s.error = g_error;
    s.engine_busy = g_engine_busy;
    s.starting = g_starting;
    s.stopping = g_stopping;
    s.paused = g_paused;
    s.auto_retry_waiting = g_auto_retry_waiting;
    s.reload_after_op = g_reload_after_op;
    s.shutting_down = g_shutting_down;
    return s;
}

struct Layout {
    RECT cpu;
    RECT gpu;
    RECT temps;
    RECT footer;
};

Layout g_layout{};

int s(int v) { return static_cast<int>(std::lround(v * g_scale)); }

template <class... Args>
std::wstring wfmt(const wchar_t* f, Args... args) {
    wchar_t buf[512];
    swprintf(buf, 512, f, args...);
    return buf;
}

HFONT make_font(int px, int weight) {
    return CreateFontW(-s(px), 0, 0, 0, weight, FALSE, FALSE, FALSE, DEFAULT_CHARSET,
                       OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY,
                       DEFAULT_PITCH | FF_DONTCARE, L"Microsoft YaHei UI");
}

// ---- small drawing helpers ------------------------------------------------

void fill_round(HDC dc, RECT r, int radius, COLORREF fill, COLORREF border) {
    HBRUSH brush = CreateSolidBrush(fill);
    HPEN pen = CreatePen(PS_SOLID, 1, border);
    HGDIOBJ old_brush = SelectObject(dc, brush);
    HGDIOBJ old_pen = SelectObject(dc, pen);
    RoundRect(dc, r.left, r.top, r.right, r.bottom, radius, radius);
    SelectObject(dc, old_brush);
    SelectObject(dc, old_pen);
    DeleteObject(brush);
    DeleteObject(pen);
}

void draw_text(HDC dc, const std::wstring& text, RECT r, HFONT font, COLORREF color,
               UINT flags = DT_LEFT | DT_SINGLELINE | DT_VCENTER | DT_NOPREFIX) {
    SetBkMode(dc, TRANSPARENT);
    SetTextColor(dc, color);
    HGDIOBJ old = SelectObject(dc, font);
    DrawTextW(dc, text.c_str(), static_cast<int>(text.size()), &r, flags);
    SelectObject(dc, old);
}

void draw_bar(HDC dc, RECT r, int percent) {
    fill_round(dc, r, r.bottom - r.top, kTrack, kTrack);
    if (percent <= 0)
        return;
    RECT fill = r;
    fill.right = r.left + static_cast<int>((r.right - r.left) * (percent / 100.0));
    if (fill.right - fill.left < (r.bottom - r.top))
        fill.right = fill.left + (r.bottom - r.top);
    fill_round(dc, fill, r.bottom - r.top, kAccent, kAccent);
}

COLORREF temp_color(int t) {
    if (t >= 80)
        return kRed;
    if (t >= 70)
        return kOrange;
    return kGreen;
}

std::wstring read_bios_string(const wchar_t* name) {
    wchar_t buf[256]{};
    DWORD size = sizeof(buf);
    if (::RegGetValueW(HKEY_LOCAL_MACHINE, L"HARDWARE\\DESCRIPTION\\System\\BIOS", name, RRF_RT_REG_SZ,
                       nullptr, buf, &size) == ERROR_SUCCESS) {
        return buf;
    }
    return {};
}

// ---- autostart scheduled task --------------------------------------------

std::wstring system_tool_path(const wchar_t* name) {
    wchar_t dir[MAX_PATH]{};
    const UINT n = ::GetSystemDirectoryW(dir, MAX_PATH);
    if (n == 0 || n >= MAX_PATH)
        return name;
    return std::wstring(dir, n) + L"\\" + name;
}

std::wstring oem_to_wide(const std::string& raw) {
    if (raw.empty())
        return {};
    const int n = ::MultiByteToWideChar(CP_OEMCP, 0, raw.data(), static_cast<int>(raw.size()),
                                        nullptr, 0);
    if (n <= 0)
        return {};
    std::wstring w(static_cast<size_t>(n), L'\0');
    ::MultiByteToWideChar(CP_OEMCP, 0, raw.data(), static_cast<int>(raw.size()), w.data(), n);
    return w;
}

// Runs a helper process hidden with a hard timeout. The command line's first
// token must already be an absolute path (system_tool_path) so CreateProcess
// never searches the application directory first. The shared helper drains
// output while the child runs, and on timeout terminates and reaps it within
// timeout_ms, so callers never race a half-finished task-store update.
bool run_hidden(const std::wstring& cmd, DWORD timeout_ms, std::wstring* output = nullptr) {
    std::string raw;
    const cfc::ProcessStatus status =
        cfc::run_process_capture(cmd, std::chrono::milliseconds(timeout_ms), output ? &raw : nullptr);
    if (output)
        *output = oem_to_wide(raw);
    return status == cfc::ProcessStatus::Ok;
}

TaskState autostart_query_state(std::wstring* detail = nullptr) {
    std::wstring out;
    const bool ok = run_hidden(L"\"" + system_tool_path(L"schtasks.exe") + L"\" /Query /TN \"" +
                                   std::wstring(kTaskName) + L"\"",
                               5000, &out);
    if (ok)
        return TaskState::Exists;
    std::wstring lower = out;
    for (wchar_t& c : lower)
        c = static_cast<wchar_t>(::towlower(c));
    static const wchar_t* const kNotFoundTokens[] = {
        L"cannot find the file specified", L"系统找不到指定的文件", L"找不到指定的文件",
        L"does not exist", L"不存在"};
    for (const wchar_t* token : kNotFoundTokens) {
        if (lower.find(token) != std::wstring::npos)
            return TaskState::NotFound;
    }
    if (detail)
        *detail = out;
    return TaskState::Error;
}

std::wstring xml_escape(const std::wstring& in) {
    std::wstring out;
    out.reserve(in.size());
    for (wchar_t c : in) {
        switch (c) {
        case L'&':
            out += L"&amp;";
            break;
        case L'<':
            out += L"&lt;";
            break;
        case L'>':
            out += L"&gt;";
            break;
        case L'"':
            out += L"&quot;";
            break;
        case L'\'':
            out += L"&apos;";
            break;
        default:
            out += c;
        }
    }
    return out;
}

bool autostart_set(bool on, std::wstring* detail = nullptr) {
    if (!on) {
        // Nothing to remove is a success; a failed query or delete must not be
        // reported as "off" (the task would silently come back at next logon).
        const TaskState state = autostart_query_state(detail);
        if (state == TaskState::NotFound)
            return true;
        if (state == TaskState::Error)
            return false;
        return run_hidden(L"\"" + system_tool_path(L"schtasks.exe") + L"\" /Delete /TN \"" +
                              std::wstring(kTaskName) + L"\" /F",
                          5000, detail);
    }

    // Run as the current user with the highest available level: an administrator
    // then gets an elevated process at logon without a UAC prompt.
    wchar_t user[256]{};
    DWORD user_len = static_cast<DWORD>(256);
    std::wstring user_name;
    if (::GetUserNameExW(NameSamCompatible, user, &user_len))
        user_name = user;

    // Task XML avoids the layered quoting that `schtasks /TR` needs for a path
    // containing spaces.
    const std::wstring principal =
        user_name.empty() ? std::wstring(L"<GroupId>S-1-5-32-544</GroupId>")
                          : L"<UserId>" + xml_escape(user_name) + L"</UserId>";

    const std::wstring xml =
        L"<?xml version=\"1.0\" encoding=\"UTF-16\"?>\n"
        L"<Task version=\"1.2\" xmlns=\"http://schemas.microsoft.com/windows/2004/02/mit/task\">\n"
        L"  <RegistrationInfo><Description>Clevo Fan Control</Description></RegistrationInfo>\n"
        L"  <Triggers><LogonTrigger><Enabled>true</Enabled></LogonTrigger></Triggers>\n"
        L"  <Principals><Principal id=\"Author\">" +
        principal +
        L"<RunLevel>HighestAvailable</RunLevel></Principal></Principals>\n"
        L"  <Settings>\n"
        L"    <MultipleInstancesPolicy>IgnoreNew</MultipleInstancesPolicy>\n"
        L"    <DisallowStartIfOnBatteries>false</DisallowStartIfOnBatteries>\n"
        L"    <StopIfGoingOnBatteries>false</StopIfGoingOnBatteries>\n"
        L"    <AllowHardTerminate>true</AllowHardTerminate>\n"
        L"    <StartWhenAvailable>true</StartWhenAvailable>\n"
        L"    <RunOnlyIfNetworkAvailable>false</RunOnlyIfNetworkAvailable>\n"
        L"    <IdleSettings><StopOnIdleEnd>false</StopOnIdleEnd>"
        L"<RestartOnIdle>false</RestartOnIdle></IdleSettings>\n"
        L"    <AllowStartOnDemand>true</AllowStartOnDemand>\n"
        L"    <Enabled>true</Enabled><Hidden>false</Hidden><RunOnlyIfIdle>false</RunOnlyIfIdle>\n"
        L"    <WakeToRun>false</WakeToRun><ExecutionTimeLimit>PT0S</ExecutionTimeLimit>\n"
        L"    <Priority>7</Priority>\n"
        L"  </Settings>\n"
        L"  <Actions Context=\"Author\"><Exec><Command>" +
        xml_escape(g_exe_path) + L"</Command><Arguments>/autostart</Arguments><WorkingDirectory>" +
        xml_escape(cfc::exe_dir().wstring()) + L"</WorkingDirectory></Exec></Actions>\n"
        L"</Task>\n";

    const auto path = cfc::data_dir() / L"autostart.xml";
    std::FILE* f = _wfopen(path.c_str(), L"wb");
    if (!f)
        return false;
    const unsigned char bom[2] = {0xFF, 0xFE};
    std::fwrite(bom, 1, 2, f);
    std::fwrite(xml.c_str(), sizeof(wchar_t), xml.size(), f);
    std::fclose(f);

    const bool ok = run_hidden(L"\"" + system_tool_path(L"schtasks.exe") + L"\" /Create /TN \"" +
                                   std::wstring(kTaskName) + L"\" /XML \"" + path.wstring() +
                                   L"\" /F",
                               15000, detail);
    std::error_code ec;
    std::filesystem::remove(path, ec);
    return ok;
}

void queue_autostart_query() {
    queue_aux_task([] {
        auto* r = new AuxResult;
        r->kind = AuxKind::AutostartQuery;
        std::wstring detail;
        r->query_state = autostart_query_state(&detail);
        r->why = cfc::to_utf8(detail);
        post_aux_result(r);
    });
}

void queue_autostart_set(bool on) {
    if (g_autostart_busy)
        return;
    g_autostart_busy = true;
    queue_aux_task([on] {
        auto* r = new AuxResult;
        r->kind = AuxKind::AutostartSet;
        r->on = on;
        std::wstring detail;
        r->ok = autostart_set(on, &detail);
        r->why = cfc::to_utf8(detail);
        post_aux_result(r);
    });
}

void queue_pcie_set(bool on, int phase, bool from_toggle) {
    if (from_toggle) {
        if (g_pcie_busy)
            return;
        g_pcie_busy = true;
    }
    const std::string cfg_path = cfc::to_utf8(g_config_path);
    queue_aux_task([on, phase, from_toggle, cfg_path] {
        auto* r = new AuxResult;
        r->kind = AuxKind::PcieSet;
        r->on = on;
        r->pcie_phase = phase;
        r->from_toggle = from_toggle;
        r->ok = cfc::power::set_pcie_saving(on, &r->why);
        if (from_toggle && r->ok)
            r->config_ok = cfc::update_config_flag(cfg_path, "pcie_saving", on);
        post_aux_result(r);
    });
}

// ---- layout --------------------------------------------------------------

// How many detail rows the cards show: duty always, RPM and power on demand.
int detail_rows() { return 1 + (g_show_rpm ? 1 : 0) + (g_show_power ? 1 : 0); }

int card_height_dip() { return 110 + detail_rows() * 22; }

void compute_layout(HWND hwnd) {
    RECT rc{};
    ::GetClientRect(hwnd, &rc);
    const int pad = s(20);
    const int card_y = s(84);
    const int card_h = s(card_height_dip());
    const int card_w = (rc.right - 3 * pad) / 2;

    g_layout.cpu = {pad, card_y, pad + card_w, card_y + card_h};
    g_layout.gpu = {pad + card_w + pad, card_y, pad + 2 * card_w + pad, card_y + card_h};

    const int temp_y = card_y + card_h + s(12);
    const int temp_h = s(64);
    g_layout.temps = {pad, temp_y, rc.right - pad, temp_y + temp_h};

    const int toggle_y = temp_y + temp_h + s(12);
    const int toggle_gap = s(16);
    int x = pad;
    g_auto_rect = {x, toggle_y, x + s(96), toggle_y + s(24)};
    x += s(96) + toggle_gap;
    g_pcie_rect = {x, toggle_y, x + s(134), toggle_y + s(24)};
    x += s(134) + toggle_gap;
    g_assist_rect = {x, toggle_y, x + s(132), toggle_y + s(24)};
    x += s(132) + toggle_gap;
    g_force_rect = {x, toggle_y, x + s(104), toggle_y + s(24)};

    const int btn_y = toggle_y + s(36);
    const int btn_h = s(32);
    g_layout.footer = {pad, rc.bottom - s(24), rc.right - pad, rc.bottom - s(4)};

    const int btn_count = 5;
    const int btn_gap = s(8);
    const int btn_w = (rc.right - 2 * pad - (btn_count - 1) * btn_gap) / btn_count;
    const int btn_ids[btn_count] = {ID_PAUSE, ID_CURVE, ID_RELOAD, ID_OPEN, ID_EXIT};
    for (int i = 0; i < btn_count; i++) {
        if (HWND h = ::GetDlgItem(hwnd, btn_ids[i]))
            ::SetWindowPos(h, nullptr, pad + i * (btn_w + btn_gap), btn_y, btn_w, btn_h,
                           SWP_NOZORDER);
    }

    if (g_tooltip) {
        const RECT* rects[] = {&g_auto_rect, &g_pcie_rect, &g_assist_rect, &g_force_rect};
        for (UINT i = 0; i < static_cast<UINT>(std::size(rects)); ++i) {
            TOOLINFOW ti{};
            ti.cbSize = sizeof(ti);
            ti.hwnd = hwnd;
            ti.uId = i + 1;
            ti.rect = *rects[i];
            ::SendMessageW(g_tooltip, TTM_NEWTOOLRECTW, 0, reinterpret_cast<LPARAM>(&ti));
        }
    }
}

// Resizes the window when RPM/power rows are shown or hidden.
void resize_for_mode(HWND hwnd) {
    RECT rc{0, 0, s(600), s(280 + card_height_dip())};
    ::AdjustWindowRectEx(&rc, WS_OVERLAPPEDWINDOW & ~WS_MAXIMIZEBOX & ~WS_THICKFRAME, FALSE, 0);
    ::SetWindowPos(hwnd, nullptr, 0, 0, rc.right - rc.left, rc.bottom - rc.top,
                   SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE);
    compute_layout(hwnd);
    ::InvalidateRect(hwnd, nullptr, FALSE);
}

// ---- painting ------------------------------------------------------------

void paint_card(HDC dc, RECT r, const wchar_t* title, const cfc::FanInput& f, bool gpu_card,
                const cfc::Snapshot& snap, bool running) {
    fill_round(dc, r, s(10), kCard, kBorder);

    const int pad = s(16);
    RECT name{r.left + pad, r.top + s(10), r.right - pad, r.top + s(30)};
    draw_text(dc, title, name, g_font_card, kText);

    if (gpu_card) {
        std::wstring mode;
        COLORREF mode_color = kMuted;
        if (snap.gpu_presence == cfc::GpuPresence::Absent) {
            mode = L"无独显";
        } else if (!snap.gpu_mode && snap.fans[1].conservative_full) {
            // Present or Unknown GPU without a usable temperature reading yet:
            // fan 2 is in the conservative 100% guard, never CPU-only mode.
            mode = snap.gpu_presence == cfc::GpuPresence::Unknown ? L"GPU 状态未知"
                                                                   : L"GPU 保护中";
            mode_color = kOrange;
        } else if (snap.gpu_presence == cfc::GpuPresence::Unknown && !snap.gpu_mode) {
            // Detection timed out / driver unavailable: make the abnormal state
            // explicit instead of claiming "无独显".
            mode = L"GPU 状态未知";
            mode_color = kOrange;
        } else if (snap.gpu_mode) {
            mode = L"独显模式";
            mode_color = kAccent;
        } else {
            mode = L"仅 CPU 模式";
        }
        RECT badge{r.right - pad - s(116), r.top + s(10), r.right - pad, r.top + s(28)};
        draw_text(dc, mode, badge, g_font_small, mode_color,
                  DT_RIGHT | DT_SINGLELINE | DT_VCENTER | DT_NOPREFIX);
    }

    const std::wstring temp =
        running ? (f.conservative_full ? L"--" : wfmt(L"%d°C", f.temp)) : L"--";
    RECT big{r.left + pad, r.top + s(32), r.right - pad, r.top + s(80)};
    draw_text(dc, temp, big, g_font_temp,
              running ? (f.conservative_full ? kOrange : temp_color(f.temp)) : kMuted);

    if (f.curve) {
        // The curve's target duty is what the fan is moving toward.
        RECT tgt{r.left + pad, r.top + s(56), r.right - pad, r.top + s(78)};
        draw_text(dc, wfmt(L"曲线 %d%%", f.curve_target), tgt, g_font_small, kAccent,
                  DT_RIGHT | DT_SINGLELINE | DT_BOTTOM | DT_NOPREFIX);
    }

    RECT bar{r.left + pad, r.top + s(92), r.right - pad, r.top + s(100)};
    draw_bar(dc, bar, running ? f.speed : 0);

    const std::wstring duty = !running ? L"--" : wfmt(L"%d%%", f.speed);

    struct Row {
        const wchar_t* label;
        std::wstring value;
    };
    std::array<Row, 3> rows{};
    int row_count = 0;
    if (g_show_rpm)
        rows[row_count++] = {L"转速", !running ? L"--"
                                      : f.rpm >= 0 ? wfmt(L"%d RPM", f.rpm)
                                                   : L"读取失败"};
    rows[row_count++] = {L"占空比", duty};
    if (g_show_power)
        rows[row_count++] = {L"平均功耗", running ? wfmt(L"%.1f W", f.avg_power) : L"--"};

    int y = r.top + s(110);
    for (int i = 0; i < row_count; ++i) {
        const auto& row = rows[i];
        RECT lab{r.left + pad, y, r.left + pad + s(72), y + s(18)};
        RECT val{r.left + pad + s(64), y, r.right - pad, y + s(18)};
        draw_text(dc, row.label, lab, g_font_small, kMuted);
        draw_text(dc, row.value, val, g_font_small, kText,
                  DT_RIGHT | DT_SINGLELINE | DT_VCENTER | DT_NOPREFIX);
        y += s(22);
    }
}

void draw_toggle(HDC dc, RECT r, bool checked, const wchar_t* label) {
    const int box = s(16);
    const int top = r.top + (r.bottom - r.top - box) / 2;
    RECT b{r.left, top, r.left + box, top + box};
    fill_round(dc, b, s(4), checked ? kAccent : kCard, checked ? kAccent : kBorder);
    if (checked) {
        HPEN pen = ::CreatePen(PS_SOLID, s(2), RGB(255, 255, 255));
        HGDIOBJ old = ::SelectObject(dc, pen);
        ::MoveToEx(dc, b.left + s(3), top + box / 2, nullptr);
        ::LineTo(dc, b.left + box / 2 - s(1), b.bottom - s(3));
        ::LineTo(dc, b.right - s(3), top + s(3));
        ::SelectObject(dc, old);
        ::DeleteObject(pen);
    }
    RECT t{b.right + s(8), r.top, r.right, r.bottom};
    draw_text(dc, label, t, g_font_body, kText,
              DT_LEFT | DT_SINGLELINE | DT_VCENTER | DT_NOPREFIX);
}

void paint_temps(HDC dc, RECT r, const cfc::DisplaySnapshot& display) {
    struct Cell {
        std::wstring label;
        bool ok;
        int value;
    };
    std::array<Cell, 4> cells{};
    int cell_count = 0;
    if (g_show_pch)
        cells[cell_count++] = {L"PCH（南桥）", display.pch_ok, display.pch_c};
    if (g_show_disk) {
        for (const auto& d : display.disks) {
            if (cell_count >= static_cast<int>(cells.size()))
                break;
            cells[cell_count++] = {d.model.empty() ? L"硬盘" : d.model, true, d.celsius};
        }
        if (display.disks.empty() && cell_count < static_cast<int>(cells.size()))
            cells[cell_count++] = {L"硬盘", false, 0};
    }
    if (cell_count == 0)
        return;

    fill_round(dc, r, s(10), kCard, kBorder);
    const int pad = s(16);
    const int inner = r.right - r.left - 2 * pad;
    const int col_w = inner / cell_count;
    for (int i = 0; i < cell_count; i++) {
        const int x = r.left + pad + static_cast<int>(i) * col_w;
        RECT label{x, r.top + s(8), x + col_w - s(10), r.top + s(26)};
        draw_text(dc, cells[i].label, label, g_font_small, kMuted,
                  DT_LEFT | DT_SINGLELINE | DT_VCENTER | DT_END_ELLIPSIS | DT_NOPREFIX);
        RECT value{x, r.top + s(24), x + col_w - s(10), r.bottom - s(4)};
        draw_text(dc, cells[i].ok ? wfmt(L"%d°C", cells[i].value) : L"--", value,
                  g_font_temp_small, cells[i].ok ? temp_color(cells[i].value) : kMuted);
    }
}

void paint(HDC dc, const RECT& rc) {
    HBRUSH bg = CreateSolidBrush(kBg);
    ::FillRect(dc, &rc, bg);
    ::DeleteObject(bg);

    // Header.
    ::DrawIconEx(dc, s(20), s(16), g_icon, s(36), s(36), 0, nullptr, DI_NORMAL);
    RECT title{s(68), s(12), rc.right - s(150), s(36)};
    draw_text(dc, kAppName, title, g_font_title, kText);
    RECT sub{s(68), s(38), rc.right - s(150), s(58)};
    const std::wstring subtitle =
        g_machine.empty() ? L"双风扇自动调速" : g_machine + L" · 双风扇自动调速";
    draw_text(dc, subtitle, sub, g_font_sub, kMuted);

    const cfc::Snapshot snap = g_engine.snapshot();
    const cfc::DisplaySnapshot display =
        g_display ? g_display->snapshot() : cfc::DisplaySnapshot{};
    const bool running = g_engine.running() && !g_error && !g_starting && !g_stopping;
    const bool write_error =
        running && (snap.fans[0].write_error || snap.fans[1].write_error);
    const bool forced = running && snap.policy.force_cooling;
    const bool assisted =
        running && !forced && (snap.policy.assist_active[0] || snap.policy.assist_active[1]);

    // Status pill. Force Cooling is intentionally visible: it explains why both
    // fans may jump to full speed despite a cool secondary heat source.
    const std::wstring status = g_starting   ? L"启动中…"
                                : g_stopping ? L"正在暂停…"
                                : g_error    ? L"错误"
                                : g_auto_retry_waiting ? L"重试中…"
                                : g_paused   ? L"已暂停"
                                : write_error ? L"控制异常"
                                : forced     ? L"强制冷却"
                                : assisted   ? L"联动辅助"
                                             : L"运行中";
    const COLORREF pill =
        g_error || write_error ? kRed
        : g_auto_retry_waiting ? kOrange
        : (g_paused || g_starting || g_stopping) ? kMuted
                                                         : forced ? kOrange : assisted ? kAccent : kGreen;
    const int pill_w = s(88);
    RECT pill_rect{rc.right - s(20) - pill_w, s(20), rc.right - s(20), s(46)};
    fill_round(dc, pill_rect, s(13), pill, pill);
    draw_text(dc, status, pill_rect, g_font_small, RGB(255, 255, 255),
              DT_CENTER | DT_SINGLELINE | DT_VCENTER | DT_NOPREFIX);

    paint_card(dc, g_layout.cpu, L"CPU 风扇", snap.fans[0], false, snap, running);
    paint_card(dc, g_layout.gpu, L"GPU 风扇", snap.fans[1], true, snap, running);
    paint_temps(dc, g_layout.temps, display);

    draw_toggle(dc, g_auto_rect, g_autostart, L"开机自启");
    draw_toggle(dc, g_pcie_rect, display.pcie_on, L"PCH 硬盘降温");
    draw_toggle(dc, g_assist_rect, g_fan_assist_enabled, L"风扇联动辅助");
    draw_toggle(dc, g_force_rect, g_force_cooling_enabled, L"强制冷却");

    std::wstring footer;
    if (g_error) {
        footer = L"错误：" + g_error_text;
    } else if (!g_notice_text.empty()) {
        footer = L"提示：" + g_notice_text;
    } else {
        const std::wstring backend = cfc::to_utf16(g_engine.backend());
        const std::wstring temp = cfc::to_utf16(g_engine.temp_source());
        footer = backend.empty() ? L"配置 config.toml" : L"EC 驱动: " + backend;
        if (!backend.empty() && !temp.empty())
            footer += L" / " + temp;
        footer += L" · 曲线调速";
        if (write_error)
            footer += L" · 风扇写入失败，重试中";
        if (forced)
            footer += L" · 强制冷却中";
        else if (assisted)
            footer += L" · 联动辅助中";
        footer += L" · 日志 cfc.log";
        if (g_paused)
            footer += L" · 已暂停";
    }
    draw_text(dc, footer, g_layout.footer, g_font_small,
              g_error || write_error ? kRed
              : !g_notice_text.empty() ? kOrange
                                       : kMuted,
              DT_LEFT | DT_SINGLELINE | DT_VCENTER | DT_END_ELLIPSIS | DT_NOPREFIX);

    const std::wstring signature = std::wstring(L"浮生如梦三千 · v") + kAppVersion;
    draw_text(dc, signature, g_layout.footer, g_font_small, kMuted,
              DT_RIGHT | DT_SINGLELINE | DT_VCENTER | DT_NOPREFIX);
}

// ---- tray ----------------------------------------------------------------

void tray_add(HWND hwnd) {
    NOTIFYICONDATAW nid{};
    nid.cbSize = sizeof(nid);
    nid.hWnd = hwnd;
    nid.uID = 1;
    nid.uFlags = NIF_ICON | NIF_MESSAGE | NIF_TIP;
    nid.uCallbackMessage = WM_TRAY;
    nid.hIcon = g_icon;
    lstrcpynW(nid.szTip, kAppName, 128);
    g_tray_added = ::Shell_NotifyIconW(NIM_ADD, &nid) != FALSE;
    if (g_tray_added) {
        ::KillTimer(hwnd, 2);
        g_tray_attempts = 0;
        cfc::log("tray icon added");
    } else if (++g_tray_attempts < 5) {
        // Started by the logon task before Explorer finished starting: retry.
        cfc::debugf("tray icon not accepted yet (error {}); retrying", ::GetLastError());
        ::SetTimer(hwnd, 2, 2000, nullptr);
    } else {
        // Without an icon the window must stay closable: WM_CLOSE exits instead
        // of hiding, otherwise the program could no longer be reached.
        ::KillTimer(hwnd, 2);
        cfc::errorf("tray icon unavailable (error {}); the window will stay reachable",
                    ::GetLastError());
    }
}

void tray_remove(HWND hwnd) {
    if (!g_tray_added)
        return;
    NOTIFYICONDATAW nid{};
    nid.cbSize = sizeof(nid);
    nid.hWnd = hwnd;
    nid.uID = 1;
    ::Shell_NotifyIconW(NIM_DELETE, &nid);
    g_tray_added = false;
}

void tray_balloon(HWND hwnd, const wchar_t* title, const wchar_t* text) {
    if (!g_tray_added)
        return;
    NOTIFYICONDATAW nid{};
    nid.cbSize = sizeof(nid);
    nid.hWnd = hwnd;
    nid.uID = 1;
    nid.uFlags = NIF_INFO;
    lstrcpynW(nid.szInfoTitle, title, 64);
    lstrcpynW(nid.szInfo, text, 256);
    nid.dwInfoFlags = NIIF_INFO;
    ::Shell_NotifyIconW(NIM_MODIFY, &nid);
}

// PrintScreen is intercepted only while one of our windows is foreground. The
// app runs elevated, and the shell's Snipping Tool hotkey cannot drive an
// elevated foreground window, so the key used to do nothing at all.
LRESULT CALLBACK low_level_keyboard(int code, WPARAM wparam, LPARAM lparam) {
    if (code == HC_ACTION && (wparam == WM_KEYDOWN || wparam == WM_SYSKEYDOWN)) {
        const auto* kb = reinterpret_cast<const KBDLLHOOKSTRUCT*>(lparam);
        if (kb->vkCode == VK_SNAPSHOT) {
            DWORD pid = 0;
            ::GetWindowThreadProcessId(::GetForegroundWindow(), &pid);
            if (pid == ::GetCurrentProcessId() && g_main_window) {
                ::PostMessageW(g_main_window, WM_SCREENSHOT, 0, 0);
                return 1; // do not let the shell also act on it
            }
        }
    }
    return ::CallNextHookEx(g_kbd_hook, code, wparam, lparam);
}

void tray_update(HWND hwnd) {
    const cfc::Snapshot snap = g_engine.snapshot();
    std::wstring tip;
    if (g_error)
        tip = g_error_text.empty() ? L"Clevo 风扇控制：错误" : L"Clevo 风扇控制：" + g_error_text;
    else if (g_auto_retry_waiting)
        tip = L"Clevo 风扇控制：EC 故障，已交还自动控制，正在自动重试接管";
    else if (g_paused || !g_engine.running())
        tip = L"Clevo 风扇控制：已暂停";
    else {
        const wchar_t* state =
            (snap.fans[0].write_error || snap.fans[1].write_error) ? L"控制异常 · "
            : snap.policy.force_cooling
                                   ? L"强制冷却 · "
                                   : (snap.policy.assist_active[0] || snap.policy.assist_active[1])
                                         ? L"联动辅助 · "
                                         : L"";
        if (!g_show_rpm)
            tip = std::wstring(state) + wfmt(L"CPU %d°C · GPU %d°C", snap.fans[0].temp,
                                             snap.fans[1].temp);
        else
            tip = std::wstring(state) + wfmt(L"CPU %d°C %dRPM · GPU %d°C %dRPM",
                                             snap.fans[0].temp, snap.fans[0].rpm,
                                             snap.fans[1].temp, snap.fans[1].rpm);
    }
    if (tip.size() > 127)
        tip.resize(127);

    NOTIFYICONDATAW nid{};
    nid.cbSize = sizeof(nid);
    nid.hWnd = hwnd;
    nid.uID = 1;
    nid.uFlags = NIF_TIP;
    lstrcpynW(nid.szTip, tip.c_str(), 128);
    ::Shell_NotifyIconW(NIM_MODIFY, &nid);
}

void show_window(HWND hwnd) {
    ::ShowWindow(hwnd, SW_SHOW);
    ::SetForegroundWindow(hwnd);
    if (g_display)
        g_display->set_visible(true);
    ::InvalidateRect(hwnd, nullptr, FALSE);
}

void update_pause_button(HWND hwnd) {
    if (HWND b = ::GetDlgItem(hwnd, ID_PAUSE)) {
        const cfc::ui_retry::PauseButton pb = cfc::ui_retry::pause_button(ui_retry_state());
        ::SetWindowTextW(b, pb.label);
        // Enabled unless there is a terminal error, an engine command is in
        // flight or the app is exiting. During an automatic re-takeover wait
        // (no command in flight) the button stays enabled: pressing "暂停调速"
        // cancels the pending retry and stays paused.
        ::EnableWindow(b, pb.enabled);
    }
}

void apply_curve_settings(HWND hwnd, const cfc::Curves& curves);
void sync_curve_ui_settings(HWND hwnd, const cfc::Curves& curves);

// Waits until no curve hot-update is queued or in flight. Called on the engine
// worker before a start/stop so a rule update can never interleave with the
// lifecycle change. Safe when the curve worker was never started or was
// already stopped (stop_curve_update_worker clears any pending request).
void wait_curve_updates_idle() {
    if (!g_curve_worker_available.load())
        return;
    std::unique_lock lock(g_curve_update_mu);
    g_curve_update_cv.wait(lock, [] {
        return !g_curve_update_busy && !g_curve_update_request.has_value();
    });
}

void engine_op_worker(std::stop_token stop) {
    for (;;) {
        EngineCommand cmd = EngineCommand::Start;
        {
            std::unique_lock lock(g_engine_mu);
            g_engine_cv.wait(lock, [&] {
                return stop.stop_requested() || !g_engine_queue.empty();
            });
            if (stop.stop_requested())
                return;
            cmd = g_engine_queue.front();
            g_engine_queue.pop_front();
        }
        wait_curve_updates_idle();
        EngineResult result;
        result.cmd = cmd;
        if (cmd == EngineCommand::Start) {
            std::string err;
            result.ok = g_engine.start(cfc::to_utf8(g_config_path), &err);
            result.error = err;
        } else {
            g_engine.stop();
            result.ok = true;
        }
        result.auto_failed = g_engine.auto_restore_failed();
        result.auto_unconfirmed = g_engine.auto_restore_unconfirmed();
        {
            std::lock_guard lock(g_engine_mu);
            g_engine_result = std::move(result);
        }
        if (HWND hwnd = g_curve_notify_window.load())
            ::PostMessageW(hwnd, WM_ENGINE_DONE, 0, 0);
    }
}

void ensure_engine_worker() {
    if (!g_engine_worker.joinable())
        g_engine_worker = std::jthread(engine_op_worker);
}

void enqueue_engine_command(EngineCommand cmd) {
    ensure_engine_worker();
    {
        std::lock_guard lock(g_engine_mu);
        g_engine_queue.push_back(cmd);
    }
    g_engine_cv.notify_one();
}

// Waits for any in-flight start/stop to finish and drops queued commands. The
// caller is responsible for the final synchronous g_engine.stop().
void stop_engine_worker() {
    if (!g_engine_worker.joinable())
        return;
    {
        std::lock_guard lock(g_engine_mu);
        g_engine_worker.request_stop();
        g_engine_queue.clear();
    }
    g_engine_cv.notify_all();
    g_engine_worker.join();
}

void request_engine_start(HWND hwnd) {
    if (g_engine_busy || g_shutting_down)
        return;
    g_engine_busy = true;
    g_starting = true;
    g_stopping = false;
    g_stop_for_fault = false;
    g_error = false;
    g_error_text.clear();
    enqueue_engine_command(EngineCommand::Start);
    update_pause_button(hwnd);
    ::InvalidateRect(hwnd, nullptr, FALSE);
}

void request_engine_stop(HWND hwnd, bool for_fault) {
    if (g_engine_busy || g_shutting_down)
        return;
    g_engine_busy = true;
    g_stopping = true;
    g_stop_for_fault = for_fault;
    enqueue_engine_command(EngineCommand::Stop);
    update_pause_button(hwnd);
    ::InvalidateRect(hwnd, nullptr, FALSE);
}

// ---- automatic re-takeover after recoverable EC faults ---------------------

void auto_retry_update_notice() {
    std::wstring notice = g_auto_retry_reason + L"，已交还 EC 自动控制；";
    notice += wfmt(L"%d 秒后自动重试接管（第 %d/%d 次）", (g_auto_retry_delay_ms + 999) / 1000,
                   std::min(g_auto_retry_attempt + 1, kAutoRetryMaxAttempts), kAutoRetryMaxAttempts);
    if (!g_auto_retry_last_error.empty())
        notice += L"。上次失败：" + g_auto_retry_last_error;
    notice += L"。点击“暂停调速”可取消自动重试";
    g_notice_text = std::move(notice);
    g_notice_is_auto_retry = true;
}

void schedule_auto_retry(HWND hwnd) {
    if (g_shutting_down || g_paused)
        return;
    const int index = std::min(g_auto_retry_attempt, kAutoRetryMaxAttempts - 1);
    g_auto_retry_delay_ms = kAutoRetryDelaysMs[index];
    g_auto_retry_waiting = true;
    auto_retry_update_notice();
    ::SetTimer(hwnd, kAutoRetryTimerId, static_cast<UINT>(g_auto_retry_delay_ms), nullptr);
    cfc::logf("EC fault: fans handed back to EC auto; automatic re-takeover scheduled in {} ms "
              "(attempt {}/{})",
              g_auto_retry_delay_ms, g_auto_retry_attempt + 1, kAutoRetryMaxAttempts);
    update_pause_button(hwnd);
    ::InvalidateRect(hwnd, nullptr, FALSE);
    tray_update(hwnd);
}

// Cancels a pending automatic re-takeover and forgets the retry history. Called
// by a manual reload and when a fresh Start supersedes a pending retry.
void reset_auto_retry(HWND hwnd, bool clear_notice) {
    ::KillTimer(hwnd, kAutoRetryTimerId);
    if (clear_notice && g_notice_is_auto_retry) {
        g_notice_text.clear();
        g_notice_is_auto_retry = false;
    }
    g_auto_retry_waiting = false;
    g_auto_retry_attempt = 0;
    g_auto_retry_delay_ms = 0;
    g_auto_retry_stable_ticks = 0;
    g_auto_retry_reason.clear();
    g_auto_retry_last_error.clear();
}

// A curve hot-update result that completes while an engine start/stop is in
// flight reflects the lifecycle transition, not a bad setting: the saved
// curve.toml is valid. Drop it instead of showing a stale rejection dialog.
void discard_stale_curve_result() {
    std::lock_guard lock(g_curve_update_mu);
    if (!g_curve_update_busy && !g_curve_update_request.has_value() &&
        g_curve_update_done_gen == g_curve_update_request_gen)
        g_curve_update_result_ready = false;
}

void on_engine_op_done(HWND hwnd) {
    if (g_shutting_down)
        return;
    EngineResult res;
    {
        std::lock_guard lock(g_engine_mu);
        if (!g_engine_result)
            return;
        res = std::move(*g_engine_result);
        g_engine_result.reset();
    }
    g_engine_busy = false;
    g_starting = false;
    g_stopping = false;
    if (res.cmd == EngineCommand::Start) {
        g_stop_for_fault = false;
        if (!res.ok) {
            cfc::errorf("start failed: {}", res.error);
            const std::wstring werr = cfc::to_utf16(res.error);
            if (cfc::ui_retry::start_failure_is_superseded(ui_retry_state())) {
                // A reload, user pause or exit superseded this attempt: the
                // reload path at the end of this handler starts fresh, and a
                // paused/exiting UI must not arm another retry or show a
                // terminal error for an operation the user already cancelled.
            } else if (g_auto_retry_attempt > 0 &&
                       g_auto_retry_attempt < kAutoRetryMaxAttempts) {
                // Automatic re-takeover failed (for example a WMI session latch
                // still waits for its stuck native call to return): back off and
                // try again instead of showing a terminal error.
                g_auto_retry_last_error = werr;
                g_error = false;
                g_error_text.clear();
                schedule_auto_retry(hwnd);
            } else if (g_auto_retry_attempt >= kAutoRetryMaxAttempts) {
                g_auto_retry_waiting = false;
                if (g_notice_is_auto_retry) {
                    g_notice_text.clear();
                    g_notice_is_auto_retry = false;
                }
                g_error = true;
                g_error_text = g_auto_retry_reason +
                    wfmt(L"，已交还 EC 自动控制；自动重试接管 %d 次均失败（", kAutoRetryMaxAttempts) +
                    werr + L"）。请检查硬件后端后重新加载。";
                cfc::errorf("automatic re-takeover gave up after {} attempts: {}",
                            kAutoRetryMaxAttempts, res.error);
            } else {
                g_error = true;
                g_error_text = werr;
            }
        } else {
            g_paused = false;
            g_error = false;
            g_error_text.clear();
            g_notice_text.clear();
            g_notice_is_auto_retry = false;
            if (g_auto_retry_attempt > 0)
                cfc::logf("automatic re-takeover succeeded (attempt {}/{})", g_auto_retry_attempt,
                          kAutoRetryMaxAttempts);
            g_auto_retry_stable_ticks = 0;
            sync_curve_ui_settings(hwnd, g_engine.curves());
            const std::string curve_warning = g_engine.curve_warning();
            if (!curve_warning.empty()) {
                cfc::logf("curve.toml migration warning: {}", curve_warning);
                tray_balloon(hwnd, kAppName, cfc::to_utf16(curve_warning).c_str());
            }
            // Restore the PCIe power saving switch if it was on last time. Wait
            // 30 s after the program starts so a power plan written by BIOS or
            // Control Center at logon cannot overwrite it afterwards; the switch
            // only touches the plan that is active at that moment.
            const auto cfg = g_engine.config();
            if (cfg && cfg->pcie_saving)
                g_pcie_wanted = true;
            if (!g_pcie_restore_scheduled && g_pcie_wanted) {
                g_pcie_restore_scheduled = true;
                ::SetTimer(hwnd, 3, 30000, nullptr);
                cfc::log("PCH/disk cooling scheduled 30 s after startup");
            }
        }
    } else {
        const bool failed = res.auto_failed;
        const bool unconfirmed = !failed && res.auto_unconfirmed;
        if (g_stop_for_fault) {
            const bool recoverable = g_fault_recoverable && !failed && !unconfirmed;
            if (failed) {
                g_error_text = g_fault_source_text +
                    L"；软件调速已停止，但交还 EC 自动控制失败。请立即检查风扇状态，"
                    L"必要时退出程序或断电重启 EC。";
                cfc::errorf("sensor fault surfaced to UI; fan control stopped; EC auto restore FAILED");
            } else if (unconfirmed) {
                g_error_text = g_fault_source_text +
                    L"；软件调速已停止，交还 EC 自动控制未确认（读回仍为手动占空比）。"
                    L"请立即检查风扇状态，必要时退出程序或断电重启 EC。";
                cfc::errorf("sensor fault surfaced to UI; fan control stopped; EC auto restore UNCONFIRMED");
            } else if (recoverable && !g_reload_after_op) {
                // Recoverable EC fault with a confirmed hand-back to EC auto:
                // retry the normal Start path with backoff instead of leaving a
                // terminal red error that needs a manual reload.
                g_paused = false;
                g_error = false;
                g_error_text.clear();
                g_auto_retry_reason = g_fault_source_text;
                g_auto_retry_last_error.clear();
                g_auto_retry_stable_ticks = 0;
                cfc::errorf("EC fault surfaced to UI; fan control stopped; EC auto restore succeeded; "
                            "automatic re-takeover scheduled");
                schedule_auto_retry(hwnd);
            } else {
                g_error_text = g_fault_source_text +
                    L"；软件调速已停止并交还 EC 自动控制。请检查硬件后端后重新加载。";
                cfc::errorf("sensor fault surfaced to UI; fan control stopped; EC auto restore succeeded");
            }
            if (!recoverable || g_reload_after_op) {
                g_error = true;
                g_paused = false;
            }
            g_fault_source_text.clear();
            g_fault_recoverable = false;
        } else if (failed) {
            g_paused = false;
            g_error = true;
            g_error_text = L"暂停时交还 EC 自动控制失败，请检查风扇状态后重新加载或退出。";
        } else if (unconfirmed) {
            // The EC accepted the hand-back sequence; the read-back just could
            // not confirm it. Pausing is a deliberate user action, so honour the
            // paused state and surface a non-blocking yellow notice instead of
            // locking the UI in a red error state.
            g_paused = true;
            g_error = false;
            g_error_text.clear();
            g_notice_text =
                L"已暂停；交还 EC 自动控制未确认（EC 已接受指令，但读回仍是手动占空比）。"
                L"请检查风扇状态，必要时重新加载或退出。";
            g_notice_is_auto_retry = false;
        } else {
            g_paused = true;
            g_error = false;
            g_error_text.clear();
            g_notice_text.clear();
            g_notice_is_auto_retry = false;
        }
        g_stop_for_fault = false;
    }
    discard_stale_curve_result();
    update_pause_button(hwnd);
    ::InvalidateRect(hwnd, nullptr, FALSE);
    tray_update(hwnd);
    if (g_reload_after_op) {
        // A reload was requested while a start/stop was still running; a fresh
        // Start re-reads config.toml and curve.toml and supersedes any pending
        // curve resync or automatic re-takeover.
        g_reload_after_op = false;
        g_curve_settings_during_op = false;
        reset_auto_retry(hwnd, true);
        request_engine_start(hwnd);
    } else if (g_curve_settings_during_op) {
        g_curve_settings_during_op = false;
        if (g_error) {
            // Saved curve.toml stays; the next successful start picks it up.
        } else if (g_engine.running()) {
            if (auto latest = cfc::load_curves(cfc::to_utf8(g_curve_path)))
                apply_curve_settings(hwnd, *latest);
        } else if (!g_paused) {
            request_engine_start(hwnd);
        }
    }
}

void sync_curve_ui_settings(HWND hwnd, const cfc::Curves& curves) {
    g_show_rpm = curves.show_rpm;
    g_show_power = curves.show_power;
    g_show_pch = curves.show_pch;
    g_show_disk = curves.show_disk;
    g_fan_assist_enabled = curves.fan_assist.enabled;
    g_force_cooling_enabled = curves.force_cooling.enabled;
    if (!curves.force_cooling.enabled) {
        g_force_cooling_persist_pending = false;
        g_force_cooling_retry_at = 0;
        g_force_cooling_retry_count = 0;
        g_force_cooling_finished_latch = false;
    }
    if (g_display)
        g_display->configure(curves);
    resize_for_mode(hwnd);
    ::InvalidateRect(hwnd, nullptr, FALSE);
}

void curve_update_worker(std::stop_token stop) {
    for (;;) {
        cfc::Curves next;
        std::uint64_t generation = 0;
        bool rearm = false;
        {
            std::unique_lock lock(g_curve_update_mu);
            g_curve_update_cv.wait(lock, [&] {
                return stop.stop_requested() || g_curve_update_request.has_value();
            });
            if (stop.stop_requested())
                return;
            next = std::move(g_curve_update_request->curves);
            rearm = g_curve_update_request->rearm_force_cooling;
            g_curve_update_request.reset();
            generation = g_curve_update_request_gen;
            g_curve_update_busy = true;
        }
        std::string why;
        const bool ok = g_engine.update_curves(next, &why, rearm);
        {
            std::lock_guard lock(g_curve_update_mu);
            g_curve_update_busy = false;
            g_curve_update_done_gen = generation;
            g_curve_update_result_ok = ok;
            g_curve_update_result_error = std::move(why);
            g_curve_update_result_ready = true;
        }
        // finish_curve_updates() may already be waiting for this exact
        // transition. PostMessage wakes the normal UI loop, not that condition
        // variable, so always notify waiters after releasing the mutex.
        g_curve_update_cv.notify_all();
        if (HWND hwnd = g_curve_notify_window.load())
            ::PostMessageW(hwnd, WM_CURVE_UPDATED, 0, 0);
    }
}

void ensure_curve_update_worker() {
    if (!g_curve_update_worker.joinable()) {
        g_curve_update_worker = std::jthread(curve_update_worker);
        g_curve_worker_available.store(true);
    }
}

void poll_curve_update_result(HWND hwnd) {
    // An engine start/stop is in flight: its completion handler discards any
    // result produced during the transition instead of reporting it as a
    // rejected setting.
    if (g_engine_busy)
        return;
    bool failed = false;
    std::string why;
    {
        std::lock_guard lock(g_curve_update_mu);
        if (!g_curve_update_result_ready || g_curve_update_busy ||
            g_curve_update_request.has_value() ||
            g_curve_update_done_gen != g_curve_update_request_gen)
            return;
        g_curve_update_result_ready = false;
        failed = !g_curve_update_result_ok;
        why = g_curve_update_result_error;
    }
    if (!failed)
        return;
    // Engine::update_curves validates before changing anything, so the running
    // Control still uses its previous mode/settings. Restore the just-saved
    // curve.toml and the displayed switches to that still-running state.
    cfc::errorf("curve settings update rejected: {}", why);
    const cfc::Curves current = g_engine.curves();
    if (!cfc::save_curves(cfc::to_utf8(g_curve_path), current))
        cfc::errorf("could not restore curve.toml after rejected update");
    sync_curve_ui_settings(hwnd, current);
    const std::wstring message = L"设置未应用，已恢复原来的曲线设置。\n\n" + cfc::to_utf16(why);
    ::MessageBoxW(hwnd, message.c_str(), kAppName, MB_ICONWARNING | MB_OK);
}

// Only explicit pause/reload/exit wait for an in-flight hot update. Ordinary
// setting changes never block the UI on a long GPU sensor query.
void finish_curve_updates(HWND hwnd) {
    if (g_curve_update_worker.joinable()) {
        std::unique_lock lock(g_curve_update_mu);
        g_curve_update_cv.wait(lock, [&] {
            return !g_curve_update_busy && !g_curve_update_request.has_value();
        });
    }
    poll_curve_update_result(hwnd);
}

void stop_curve_update_worker() {
    if (!g_curve_update_worker.joinable())
        return;
    {
        std::lock_guard lock(g_curve_update_mu);
        g_curve_update_worker.request_stop();
        // Drop an unstarted request so wait_curve_updates_idle() can never
        // block forever on a worker that has already exited.
        g_curve_update_request.reset();
    }
    g_curve_update_cv.notify_all();
    g_curve_update_worker.join();
    g_curve_worker_available.store(false);
}

void toggle_pause(HWND hwnd) {
    const cfc::ui_retry::PauseAction action = cfc::ui_retry::decide_pause(ui_retry_state());
    switch (action) {
    case cfc::ui_retry::PauseAction::None:
        return;
    case cfc::ui_retry::PauseAction::Start:
        // Resuming supersedes any pending automatic re-takeover (including the
        // defensive paused+timer-armed combination) before the fresh Start.
        reset_auto_retry(hwnd, true);
        request_engine_start(hwnd);
        return;
    case cfc::ui_retry::PauseAction::Stop:
        // A deliberate user pause ends any running retry episode.
        reset_auto_retry(hwnd, true);
        request_engine_stop(hwnd, false);
        return;
    case cfc::ui_retry::PauseAction::CancelRetryAndPause: {
        // Waiting period: kill the timer first so it can never auto-start
        // later, then record the deliberate paused state. The engine already
        // stopped and the fans are on EC auto (the fault hand-back was
        // confirmed before a retry was scheduled), so no Stop command is sent.
        reset_auto_retry(hwnd, true);
        g_error = false;
        g_error_text.clear();
        if (g_engine.running()) {
            // Defensive: if the engine is somehow still running, use the
            // normal stop path so UI and Engine state stay consistent.
            request_engine_stop(hwnd, false);
            return;
        }
        g_paused = true;
        cfc::log("automatic re-takeover cancelled by user pause");
        update_pause_button(hwnd);
        ::InvalidateRect(hwnd, nullptr, FALSE);
        tray_update(hwnd);
        return;
    }
    }
}

void reload_config(HWND hwnd) {
    if (g_shutting_down)
        return;
    // A manual reload supersedes any pending automatic re-takeover and starts
    // with a fresh retry budget.
    reset_auto_retry(hwnd, true);
    // Engine::start() stops an existing control first, and the worker waits for
    // any in-flight curve update before starting, so one Start command covers
    // the old stop()+start() reload path without blocking the UI thread.
    if (g_engine_busy) {
        // Remember the request and restart as soon as the running operation
        // finishes, so a backend/menu reload is never silently dropped.
        g_reload_after_op = true;
        return;
    }
    request_engine_start(hwnd);
}

// Curve/assist/force settings only need a rules update. Keep the backend,
// cached temperatures and current fan duties in place, and perform the join
// that may wait on a sensor query on the worker thread rather than the UI.
void apply_curve_settings(HWND hwnd, const cfc::Curves& curves) {
    // While a Force Cooling completion is latched off, never re-arm it from a
    // stale enabled=true (e.g. an old copy written by the curve editor).
    cfc::Curves next = curves;
    if (g_force_cooling_finished_latch && next.force_cooling.enabled)
        next.force_cooling.enabled = false;
    if (g_engine_busy) {
        // A start/stop is in flight; remember that the saved file is newer than
        // what the running engine may have loaded and resync on completion.
        g_curve_settings_during_op = true;
        sync_curve_ui_settings(hwnd, next);
        return;
    }
    if (!g_engine.running()) {
        reload_config(hwnd);
        return;
    }
    ensure_curve_update_worker();
    const bool rearm_force =
        next.force_cooling.enabled && !g_force_cooling_enabled && !g_force_cooling_finished_latch;
    sync_curve_ui_settings(hwnd, next);
    {
        std::lock_guard lock(g_curve_update_mu);
        g_curve_update_request = PendingCurveUpdate{next, rearm_force};
        ++g_curve_update_request_gen;
        g_curve_update_result_ready = false;
    }
    g_curve_update_cv.notify_one();
}

// Force Cooling is a manual request. The policy reports it finished when an
// active run cooled down or was cancelled immediately because both readings
// were already below target. Turn the persisted switch off so it stays off
// after reload; the running Control already keeps its completed latch.
constexpr int kForceCoolingPersistMaxAttempts = 5;

void persist_finished_force_cooling(HWND hwnd) {
    if (g_force_cooling_enabled) {
        if (!g_force_cooling_persist_pending) {
            const auto snap = g_engine.snapshot();
            if (!snap.policy.force_cooling_finished)
                return;
            // Auto-finished: flip the displayed switch off immediately so it can
            // never be re-armed by a stale copy, then persist the change.
            g_force_cooling_enabled = false;
            g_force_cooling_finished_latch = true;
            g_force_cooling_persist_pending = true;
            g_force_cooling_retry_count = 0;
            g_force_cooling_retry_at = 0;
            ::InvalidateRect(hwnd, nullptr, FALSE);
        }
    } else if (!g_force_cooling_persist_pending) {
        return;
    }
    // While the modal curve editor is open its in-memory copy still says
    // enabled=true; writing now would just be overwritten when the user saves.
    // The completion stays latched in memory and is reconciled after it closes.
    if (g_curve_editor_open)
        return;
    const ULONGLONG now = ::GetTickCount64();
    if (now < g_force_cooling_retry_at)
        return;
    const auto fail_retry = [&](const char* message) {
        ++g_force_cooling_retry_count;
        if (g_force_cooling_retry_count >= kForceCoolingPersistMaxAttempts) {
            g_force_cooling_persist_pending = false;
            g_force_cooling_retry_at = 0;
            cfc::errorf("{}; giving up after {} attempts", message,
                        g_force_cooling_retry_count);
            tray_balloon(hwnd, kAppName,
                         L"强制冷却已完成，但无法写入 curve.toml；重启后开关状态可能仍显示为开启。");
            return;
        }
        g_force_cooling_persist_pending = true;
        g_force_cooling_retry_at = now + 5000;
        cfc::errorf("{}; retry {}/{} in 5 s", message, g_force_cooling_retry_count,
                    kForceCoolingPersistMaxAttempts);
    };
    auto curves = cfc::load_curves(cfc::to_utf8(g_curve_path));
    if (!curves) {
        fail_retry("Force Cooling finished, but curve.toml could not be read");
        return;
    }
    if (curves->force_cooling.enabled) {
        curves->force_cooling.enabled = false;
        if (!cfc::save_curves(cfc::to_utf8(g_curve_path), *curves)) {
            fail_retry("Force Cooling finished, but curve.toml could not be saved");
            return;
        }
    }
    g_force_cooling_enabled = false;
    g_force_cooling_persist_pending = false;
    g_force_cooling_retry_at = 0;
    g_force_cooling_retry_count = 0;
    g_force_cooling_finished_latch = false;
    cfc::log("Force Cooling finished/cancelled: CPU and GPU are both below target");
    ::InvalidateRect(hwnd, nullptr, FALSE);
}

// Text for the EC fault that halted the engine. Only a real timeout (or an
// unknown backend latch) may say "EC 底层操作超时"; a readback mismatch or a
// rejected write keeps its own wording.
std::wstring ec_fault_text(cfc::EcFault reason) {
    switch (reason) {
    case cfc::EcFault::VerifyMismatch:
        return L"风扇占空比回读与写入目标不一致（EC 未按写入值运行）";
    case cfc::EcFault::ReadbackFailed:
        return L"风扇占空比回读连续失败";
    case cfc::EcFault::WriteFailed:
        return L"EC 连续拒绝写入风扇占空比";
    case cfc::EcFault::Timeout:
        return L"EC 底层操作超时，硬件状态不确定";
    case cfc::EcFault::None:
    default:
        return L"EC 后端无响应，硬件状态不确定";
    }
}

// The sampler stops steering and requests EC auto on sustained CPU temperature
// failure. Join its already-finished workers here; an EC fault whose hand-back
// to EC auto succeeds is retried automatically in on_engine_op_done(), while
// sensor faults stay in a persistent UI error state until a manual reload.
void poll_control_fault(HWND hwnd) {
    if (g_error || g_starting || g_stopping || g_engine_busy || !g_engine.running())
        return;
    const auto snap = g_engine.snapshot();
    const bool cpu_fault = snap.cpu_temp_fault;
    const bool gpu_fault = snap.gpu_temp_fault;
    const bool ec_fault = snap.ec_unresponsive;
    const bool sensor_fault = snap.sensor_unresponsive;
    if (!cpu_fault && !gpu_fault && !ec_fault && !sensor_fault)
        return;
    // Stop off the UI thread (the worker first drains any curve hot-update);
    // the resulting error state and EC hand-back outcome are applied in
    // on_engine_op_done() so the window keeps repainting meanwhile.
    g_fault_source_text =
        ec_fault ? ec_fault_text(snap.ec_fault_reason)
                 : (sensor_fault ? L"传感器底层调用超时（MSR/PawnIO/NVML），硬件状态可能不确定"
                                 : (cpu_fault ? L"CPU 温度连续读取失败"
                                              : L"GPU 温度连续读取失败"));
    // Only EC faults are retried automatically once the hand-back confirmed.
    g_fault_recoverable = ec_fault;
    request_engine_stop(hwnd, true);
}

// Southbridge / SSD cooling: switch the active power plan's PCIe link state
// power management to maximum savings (and bounce the plan so it applies).
void toggle_pcie_saving(HWND hwnd) {
    if (g_pcie_busy)
        return;
    // The power-plan change bounces the plan (Sleep 150 ms) and writes
    // config.toml; run it on the helper worker so the UI never blocks.
    queue_pcie_set(!cfc::power::pcie_saving_active(), 0, true);
    (void)hwnd;
}

// Writes one [general] key and restarts the engine so the new backend or
// temperature source takes effect without restarting the whole program.
void switch_setting(HWND hwnd, const char* key, const char* value) {
    if (!cfc::update_config_keys(cfc::to_utf8(g_config_path), {{key, value}})) {
        ::MessageBoxW(hwnd, L"无法写入 config.toml。", kAppName, MB_ICONERROR | MB_OK);
        return;
    }
    reload_config(hwnd);
}

// Toggles both detail rows at once. The separate switches live in the curve
// editor; this tray shortcut is for quickly silencing the readouts.
void toggle_compact(HWND hwnd) {
    auto curves = cfc::load_curves(cfc::to_utf8(g_curve_path));
    if (!curves)
        return;
    const bool hide = curves->show_rpm || curves->show_power;
    curves->show_rpm = !hide;
    curves->show_power = !hide;
    if (!cfc::save_curves(cfc::to_utf8(g_curve_path), *curves)) {
        ::MessageBoxW(hwnd, L"无法写入 curve.toml。", kAppName, MB_ICONERROR | MB_OK);
        return;
    }
    apply_curve_settings(hwnd, *curves);
}

// Main-window policy switches persist to curve.toml, then hot-update the rules
// so the pure policy layer and the curve editor see the same enabled state
// without dropping cached readings or resetting the fans.
void toggle_policy(HWND hwnd, bool assist) {
    auto curves = cfc::load_curves(cfc::to_utf8(g_curve_path));
    if (!curves) {
        ::MessageBoxW(hwnd, L"curve.toml 无法读取，未修改策略开关。", kAppName,
                      MB_ICONERROR | MB_OK);
        return;
    }
    if (assist)
        curves->fan_assist.enabled = !curves->fan_assist.enabled;
    else {
        // Force Cooling can be auto-finished in the UI before a new manual
        // request: base the next state on the displayed switch, not on a
        // potentially stale persisted value.
        const bool turn_on = !g_force_cooling_enabled;
        curves->force_cooling.enabled = turn_on;
        if (turn_on) {
            // An explicit new request supersedes any pending completion
            // persistence so the fresh enabled=true is not stripped afterwards.
            g_force_cooling_finished_latch = false;
            g_force_cooling_persist_pending = false;
            g_force_cooling_retry_count = 0;
            g_force_cooling_retry_at = 0;
        }
    }
    if (!cfc::save_curves(cfc::to_utf8(g_curve_path), *curves)) {
        ::MessageBoxW(hwnd, L"无法写入 curve.toml。", kAppName, MB_ICONERROR | MB_OK);
        return;
    }
    apply_curve_settings(hwnd, *curves);
}

void open_config_dir(HWND hwnd) {
    const auto dir = std::filesystem::path(g_config_path).parent_path();
    ::ShellExecuteW(hwnd, L"open", dir.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
}

void toggle_autostart(HWND hwnd, bool on) {
    // schtasks can block for seconds; run off the UI thread and report back
    // through WM_AUX_DONE.
    queue_autostart_set(on);
    (void)hwnd;
}

void handle_aux_result(HWND hwnd, AuxResult* raw) {
    std::unique_ptr<AuxResult> r(raw);
    switch (r->kind) {
    case AuxKind::AutostartQuery:
        if (r->query_state == TaskState::Exists)
            g_autostart = true;
        else if (r->query_state == TaskState::NotFound)
            g_autostart = false;
        else
            cfc::errorf("autostart query failed: {}", r->why);
        ::InvalidateRect(hwnd, nullptr, FALSE);
        break;
    case AuxKind::AutostartSet:
        g_autostart_busy = false;
        if (r->ok) {
            g_autostart = r->on;
        } else {
            ::MessageBoxW(hwnd, L"无法更新开机自启计划任务。\n请确认以管理员身份运行。", kAppName,
                          MB_ICONERROR | MB_OK);
            queue_autostart_query();
        }
        ::InvalidateRect(hwnd, nullptr, FALSE);
        break;
    case AuxKind::PcieSet:
        if (r->from_toggle)
            g_pcie_busy = false;
        if (!r->ok) {
            if (r->from_toggle) {
                const std::wstring message =
                    L"无法修改电源计划：\r\n" + cfc::to_utf16(r->why);
                ::MessageBoxW(hwnd, message.c_str(), kAppName, MB_ICONERROR | MB_OK);
            } else if (r->pcie_phase == 30) {
                cfc::errorf("PCH/disk cooling after startup delay failed: {}", r->why);
            } else {
                cfc::errorf("PCH/disk cooling 60 s re-check failed: {}", r->why);
            }
            break;
        }
        g_pcie_wanted = r->on;
        g_pcie_restore_scheduled = true;
        if (r->pcie_phase == 30)
            cfc::log("PCH/disk cooling applied 30 s after startup");
        else if (r->pcie_phase == 60)
            cfc::log("PCH/disk cooling re-applied 60 s after startup");
        if (r->from_toggle && !r->config_ok) {
            cfc::errorf("pcie_saving changed but config.toml could not be written");
            ::MessageBoxW(hwnd,
                          L"已临时切换电源设置，但无法写入 config.toml，重启软件后设置不会保留。",
                          kAppName, MB_ICONWARNING | MB_OK);
        }
        ::InvalidateRect(hwnd, nullptr, FALSE);
        break;
    }
}

void shutdown_app(HWND hwnd) {
    g_shutting_down = true;
    // Kill the automatic re-takeover timer first: no queued/already-posted
    // WM_TIMER may start the engine after shutdown has begun.
    reset_auto_retry(hwnd, true);
    finish_curve_updates(hwnd);
    stop_curve_update_worker();
    stop_aux_worker();
    stop_engine_worker();
    g_engine.stop();
    tray_remove(hwnd);
    ::DestroyWindow(hwnd);
}

// ---- window procedure ----------------------------------------------------

LRESULT CALLBACK wnd_proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    // Explorer restarted: the old icon is gone, register a new one.
    if (g_taskbar_created != 0 && msg == g_taskbar_created) {
        g_tray_added = false;
        g_tray_attempts = 0;
        tray_add(hwnd);
        return 0;
    }
    if (msg == WM_CURVE_UPDATED) {
        poll_curve_update_result(hwnd);
        return 0;
    }
    if (msg == WM_AUX_DONE) {
        handle_aux_result(hwnd, reinterpret_cast<AuxResult*>(lp));
        return 0;
    }
    if (msg == WM_ENGINE_DONE) {
        on_engine_op_done(hwnd);
        return 0;
    }

    switch (msg) {
    case WM_CREATE: {
        g_font_title = make_font(19, FW_SEMIBOLD);
        g_font_sub = make_font(12, FW_NORMAL);
        g_font_card = make_font(13, FW_SEMIBOLD);
        g_font_temp = make_font(38, FW_SEMIBOLD);
    g_font_temp_small = make_font(26, FW_SEMIBOLD);
        g_font_body = make_font(13, FW_NORMAL);
        g_font_small = make_font(12, FW_NORMAL);

        auto make_button = [&](int id, const wchar_t* text) {
            HWND b = ::CreateWindowExW(0, L"BUTTON", text, WS_CHILD | WS_VISIBLE | WS_TABSTOP, 0, 0,
                                       0, 0, hwnd, reinterpret_cast<HMENU>(id), g_inst, nullptr);
            ::SendMessageW(b, WM_SETFONT, reinterpret_cast<WPARAM>(g_font_body), TRUE);
            return b;
        };
        make_button(ID_PAUSE, L"暂停调速");
        make_button(ID_CURVE, L"风扇曲线");
        make_button(ID_RELOAD, L"重新加载");
        make_button(ID_OPEN, L"配置目录");
        make_button(ID_EXIT, L"退出");

        // The PCIe switch is drawn by paint(); this tooltip is its hover hint.
        g_tooltip = ::CreateWindowExW(WS_EX_TOPMOST, TOOLTIPS_CLASSW, nullptr,
                                      WS_POPUP | TTS_ALWAYSTIP | TTS_NOPREFIX, CW_USEDEFAULT,
                                      CW_USEDEFAULT, CW_USEDEFAULT, CW_USEDEFAULT, hwnd, nullptr,
                                      g_inst, nullptr);
        compute_layout(hwnd);
        if (g_tooltip) {
            ::SendMessageW(g_tooltip, TTM_SETMAXTIPWIDTH, 0, s(420));
            auto add_tip = [&](UINT id, const RECT& rect, const wchar_t* text) {
                TOOLINFOW ti{};
                ti.cbSize = sizeof(ti);
                ti.uFlags = TTF_SUBCLASS;
                ti.hwnd = hwnd;
                ti.uId = id;
                ti.rect = rect;
                ti.lpszText = const_cast<wchar_t*>(text);
                ::SendMessageW(g_tooltip, TTM_ADDTOOLW, 0, reinterpret_cast<LPARAM>(&ti));
            };
            add_tip(1, g_auto_rect,
                    L"开机自启：登录 Windows 后以最高可用权限自动启动 Clevo 风扇控制。");
            add_tip(2, g_pcie_rect,
                    L"PCH 硬盘降温：把当前电源计划的「PCI Express → 链接状态电源管理」设为"
                    L"「最大电源节省量」（AC 与电池都设），并自动切换一次电源计划使其立即生效；"
                    L"可降低 PCH（南桥）和硬盘温度。再次点击开关恢复原来的值。");
            add_tip(3, g_assist_rect,
                    L"风扇联动辅助：当一侧风扇已接近满转、另一侧热源仍较凉时，为较凉一侧风扇"
                    L"额外增加 5/10/15% PWM，帮助整机排热。只在曲线模式生效；详细阈值、方向"
                    L"和补偿可在「风扇曲线」的「联动辅助」分页调整。");
            add_tip(4, g_force_rect,
                    L"强制冷却：游戏后快速降温的手动开关。开启时先检查温度：CPU 或 GPU 任一达到"
                    L"目标（默认 60°C）才双风扇 100% 全速；两者都低于目标则自动取消。"
                    L"不会因温度升高自行开启。CPU 与 GPU 都低于目标后自动关闭，也可再次点击关闭；"
                    L"目标温度在「风扇曲线」中设置。");
        }

        ::SendMessageW(hwnd, WM_SETICON, ICON_BIG,
                       reinterpret_cast<LPARAM>(::LoadImageW(g_inst, MAKEINTRESOURCEW(1), IMAGE_ICON,
                                                             s(32), s(32), LR_DEFAULTCOLOR)));
        ::SendMessageW(hwnd, WM_SETICON, ICON_SMALL,
                       reinterpret_cast<LPARAM>(::LoadImageW(g_inst, MAKEINTRESOURCEW(1), IMAGE_ICON,
                                                             s(16), s(16), LR_DEFAULTCOLOR)));

        tray_add(hwnd);
        g_taskbar_created = ::RegisterWindowMessageW(L"TaskbarCreated");
        g_main_window = hwnd;
        g_aux_hwnd.store(hwnd);
        g_curve_notify_window.store(hwnd);
        g_kbd_hook = ::SetWindowsHookExW(WH_KEYBOARD_LL, low_level_keyboard, nullptr, 0);
        if (!g_kbd_hook)
            cfc::errorf("keyboard hook failed: {}", ::GetLastError());
        update_pause_button(hwnd);

        // Query the scheduled task asynchronously so a slow Task Scheduler
        // service cannot block window creation / the first paint.
        queue_autostart_query();

        g_display = std::make_unique<cfc::DisplaySensors>();
        ::SetTimer(hwnd, 1, 1000, nullptr);
        ::PostMessageW(hwnd, WM_START_ENGINE, 0, 0);
        return 0;
    }

    case WM_START_ENGINE:
        request_engine_start(hwnd);
        return 0;

    case WM_POWERBROADCAST:
        if (wp == PBT_APMRESUMEAUTOMATIC || wp == PBT_APMRESUMESUSPEND ||
            wp == PBT_APMRESUMECRITICAL) {
            // Drive letters, USB bridges and NVMe namespaces can move or come
            // back with stale cached temperatures after sleep; drop the disk
            // enumeration cache and make the display sensors re-sample now.
            cfc::disk::invalidate_cache();
            if (g_display)
                g_display->refresh_now();
            cfc::log("resumed from sleep: disk cache invalidated and display sensors refreshed");
        }
        return TRUE;

    case WM_SHOW_WINDOW:
        show_window(hwnd);
        return 0;

    case WM_SCREENSHOT:
        if (cfc::capture_screen_to_clipboard())
            tray_balloon(hwnd, L"Clevo 风扇控制", L"整屏截图已复制到剪贴板，可直接粘贴。");
        else
            ::MessageBeep(MB_ICONWARNING);
        return 0;

    case WM_TIMER:
        if (wp == kAutoRetryTimerId) {
            ::KillTimer(hwnd, kAutoRetryTimerId);
            const cfc::ui_retry::RetryTimerDecision decision =
                cfc::ui_retry::decide_retry_timer(ui_retry_state());
            if (decision == cfc::ui_retry::RetryTimerDecision::Ignore)
                return 0;
            if (decision == cfc::ui_retry::RetryTimerDecision::Reschedule) {
                // Another engine operation is in flight; try again shortly.
                ::SetTimer(hwnd, kAutoRetryTimerId, 1000, nullptr);
                return 0;
            }
            g_auto_retry_waiting = false;
            ++g_auto_retry_attempt;
            g_auto_retry_stable_ticks = 0;
            g_notice_text = g_auto_retry_reason + L"，已交还 EC 自动控制；" +
                            wfmt(L"正在自动重试接管（第 %d/%d 次）…", g_auto_retry_attempt,
                                 kAutoRetryMaxAttempts);
            g_notice_is_auto_retry = true;
            cfc::logf("automatic re-takeover attempt {}/{} starting", g_auto_retry_attempt,
                      kAutoRetryMaxAttempts);
            request_engine_start(hwnd);
            return 0;
        }
        if (wp == 3) {
            ::KillTimer(hwnd, 3);
            if (g_pcie_wanted && !cfc::power::pcie_saving_active())
                queue_pcie_set(true, 30, false);
            // One more check a minute after startup, in case another program
            // rewrote the plan between logon and now.
            ::SetTimer(hwnd, 4, 30000, nullptr);
            return 0;
        }
        if (wp == 4) {
            ::KillTimer(hwnd, 4);
            if (g_pcie_wanted && !cfc::power::pcie_saving_active())
                queue_pcie_set(true, 60, false);
            return 0;
        }
        if (wp == 2) {
            if (!g_tray_added && g_tray_attempts < 5)
                tray_add(hwnd);
            else if (g_tray_attempts >= 5)
                ::KillTimer(hwnd, 2);
            return 0;
        }
        // PCH/disk/PCIe status is collected by DisplaySensors on a background
        // thread only while this window is visible. The UI timer now just paints
        // and updates the tray tooltip; it never calls hardware/system sensors.
        {
            static int ticks = 0;
            poll_curve_update_result(hwnd);
            poll_control_fault(hwnd);
            persist_finished_force_cooling(hwnd);
            // A re-takeover that has kept the engine healthy for a minute ends
            // the retry episode: a later fault starts with a fresh budget.
            if (g_engine.running() && !g_engine_busy && !g_error && !g_starting &&
                !g_stopping && !g_auto_retry_waiting) {
                if (g_auto_retry_attempt > 0 &&
                    ++g_auto_retry_stable_ticks >= kAutoRetryStableTicks) {
                    cfc::log("automatic re-takeover stable for 60 s; retry budget reset");
                    g_auto_retry_attempt = 0;
                    g_auto_retry_stable_ticks = 0;
                    g_auto_retry_reason.clear();
                    g_auto_retry_last_error.clear();
                }
            } else {
                g_auto_retry_stable_ticks = 0;
            }
            const bool visible = ::IsWindowVisible(hwnd) != FALSE;
            if (g_display)
                g_display->set_visible(visible);
            static bool was_visible = false;
            static std::uint64_t painted_snapshot = ~std::uint64_t{0};
            static std::uint64_t painted_display = ~std::uint64_t{0};
            if (visible) {
                const auto snapshot_now = g_engine.snapshot_sequence();
                const auto display_now = g_display ? g_display->revision() : 0;
                if (!was_visible || snapshot_now != painted_snapshot ||
                    display_now != painted_display) {
                    painted_snapshot = snapshot_now;
                    painted_display = display_now;
                    ::InvalidateRect(hwnd, nullptr, FALSE);
                }
                was_visible = true;
            } else {
                was_visible = false;
            }
            if (++ticks % 5 == 0)
                tray_update(hwnd);
        }
        return 0;

    case WM_ERASEBKGND:
        return 1;

    case WM_CTLCOLORBTN:
        break;

    case WM_LBUTTONDOWN: {
        const POINT pt{GET_X_LPARAM(lp), GET_Y_LPARAM(lp)};
        if (::PtInRect(&g_auto_rect, pt)) {
            toggle_autostart(hwnd, !g_autostart);
            ::InvalidateRect(hwnd, nullptr, FALSE);
            return 0;
        }
        if (::PtInRect(&g_pcie_rect, pt)) {
            toggle_pcie_saving(hwnd);
            return 0;
        }
        if (::PtInRect(&g_assist_rect, pt)) {
            toggle_policy(hwnd, true);
            return 0;
        }
        if (::PtInRect(&g_force_rect, pt)) {
            toggle_policy(hwnd, false);
            return 0;
        }
        break;
    }

    case WM_PAINT: {
        PAINTSTRUCT ps{};
        HDC dc = ::BeginPaint(hwnd, &ps);
        RECT rc{};
        ::GetClientRect(hwnd, &rc);
        HDC mem = ::CreateCompatibleDC(dc);
        HBITMAP bmp = ::CreateCompatibleBitmap(dc, rc.right, rc.bottom);
        HGDIOBJ old = ::SelectObject(mem, bmp);
        paint(mem, rc);
        ::BitBlt(dc, 0, 0, rc.right, rc.bottom, mem, 0, 0, SRCCOPY);
        ::SelectObject(mem, old);
        ::DeleteObject(bmp);
        ::DeleteDC(mem);
        ::EndPaint(hwnd, &ps);
        return 0;
    }

    case WM_COMMAND: {
        switch (LOWORD(wp)) {
        case ID_PAUSE:
        case ID_TRAY_PAUSE:
            toggle_pause(hwnd);
            return 0;
        case ID_RELOAD:
        case ID_TRAY_RELOAD:
            reload_config(hwnd);
            return 0;
        case ID_OPEN:
            open_config_dir(hwnd);
            return 0;
        case ID_CURVE: {
            g_curve_editor_open = true;
            const bool saved = cfc::show_curve_editor(hwnd, g_inst, g_curve_path);
            g_curve_editor_open = false;
            // If Force Cooling auto-finished while the modal editor was open, its
            // stale copy may have just written enabled=true back. Reconcile the
            // finished state before applying anything to the running engine.
            if (g_force_cooling_persist_pending || g_force_cooling_finished_latch) {
                g_force_cooling_persist_pending = true;
                g_force_cooling_retry_at = 0;
                g_force_cooling_retry_count = 0;
                persist_finished_force_cooling(hwnd);
            }
            if (saved) {
                if (auto curves = cfc::load_curves(cfc::to_utf8(g_curve_path)))
                    apply_curve_settings(hwnd, *curves);
                else
                    reload_config(hwnd);
            }
            return 0;
        }
        case ID_BACKEND_WMI:
            switch_setting(hwnd, "ec_backend", "wmi");
            return 0;
        case ID_BACKEND_PAWNIO:
            switch_setting(hwnd, "ec_backend", "pawnio");
            return 0;
        case ID_TEMP_WMI:
            switch_setting(hwnd, "temp_source", "wmi");
            return 0;
        case ID_TEMP_PAWNIO:
            switch_setting(hwnd, "temp_source", "pawnio");
            return 0;
        case ID_TRAY_PCIE:
            toggle_pcie_saving(hwnd);
            return 0;
        case ID_EXIT:
        case ID_TRAY_EXIT:
            shutdown_app(hwnd);
            return 0;
        case ID_TRAY_SHOW:
            show_window(hwnd);
            return 0;
        case ID_TRAY_AUTOSTART:
            toggle_autostart(hwnd, !g_autostart);
            return 0;
        case ID_TRAY_COMPACT:
            toggle_compact(hwnd);
            return 0;
        case ID_TRAY_SHOT:
            ::PostMessageW(hwnd, WM_SCREENSHOT, 0, 0);
            return 0;
        default:
            return 0;
        }
    }

    case WM_TRAY:
        if (LOWORD(lp) == WM_LBUTTONUP || LOWORD(lp) == WM_LBUTTONDBLCLK) {
            show_window(hwnd);
        } else if (LOWORD(lp) == WM_RBUTTONUP) {
            HMENU menu = ::CreatePopupMenu();
            ::AppendMenuW(menu, MF_STRING, ID_TRAY_SHOW, L"显示主界面");
            ::AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
            const cfc::ui_retry::PauseButton tray_pause =
                cfc::ui_retry::pause_button(ui_retry_state());
            ::AppendMenuW(menu, MF_STRING | (g_paused ? MF_CHECKED : 0) |
                                    (tray_pause.enabled ? 0 : MF_GRAYED),
                          ID_TRAY_PAUSE, tray_pause.label);
            ::AppendMenuW(menu, MF_STRING | (g_autostart ? MF_CHECKED : 0), ID_TRAY_AUTOSTART,
                          L"开机自启");
            ::AppendMenuW(menu, MF_STRING | (!g_show_rpm && !g_show_power ? MF_CHECKED : 0),
                          ID_TRAY_COMPACT, L"精简显示（隐藏转速/功耗）");
            ::AppendMenuW(menu, MF_STRING, ID_TRAY_SHOT, L"截屏到剪贴板 (PrintScreen)");
            ::AppendMenuW(menu, MF_STRING, ID_TRAY_RELOAD, L"重新加载配置");

            // Backend / temperature source. The check marks follow what is
            // actually running, so "auto" shows the path that won.
            const std::wstring cur_backend = cfc::to_utf16(g_engine.backend());
            const bool wmi_on = cur_backend == L"WMI";
            const bool pawnio_on = cur_backend.rfind(L"PawnIO", 0) == 0;
            const bool ec_temp = cfc::to_utf16(g_engine.temp_source()) == L"EC";
            ::AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
            ::AppendMenuW(menu, MF_STRING | (wmi_on ? MF_CHECKED : 0), ID_BACKEND_WMI,
                          L"风扇后端：WMI（无驱动）");
            ::AppendMenuW(menu, MF_STRING | (pawnio_on ? MF_CHECKED : 0), ID_BACKEND_PAWNIO,
                          L"风扇后端：PawnIO");
            ::AppendMenuW(menu, MF_STRING | (ec_temp ? MF_CHECKED : 0), ID_TEMP_WMI,
                          L"温度来源：WMI（EC）");
            ::AppendMenuW(menu, MF_STRING | (!ec_temp ? MF_CHECKED : 0), ID_TEMP_PAWNIO,
                          L"温度来源：PawnIO（MSR）");
            ::AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
            ::AppendMenuW(menu,
                          MF_STRING | (cfc::power::pcie_saving_active() ? MF_CHECKED : 0),
                          ID_TRAY_PCIE, L"PCH 硬盘降温");
            ::AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
            ::AppendMenuW(menu, MF_STRING, ID_TRAY_EXIT, L"退出");

            POINT pt{};
            ::GetCursorPos(&pt);
            ::SetForegroundWindow(hwnd);
            const int cmd = ::TrackPopupMenu(menu, TPM_RIGHTBUTTON | TPM_RETURNCMD, pt.x, pt.y, 0,
                                             hwnd, nullptr);
            ::DestroyMenu(menu);
            if (cmd)
                ::SendMessageW(hwnd, WM_COMMAND, cmd, 0);
        }
        return 0;

    case WM_CLOSE:
        if (!g_tray_added) {
            // No tray icon means no way back from a hidden window.
            shutdown_app(hwnd);
            return 0;
        }
        // Hide to the tray: the fans must keep being controlled.
        ::ShowWindow(hwnd, SW_HIDE);
        if (g_display)
            g_display->set_visible(false);
        if (!g_balloon_shown) {
            tray_balloon(hwnd, L"Clevo 风扇控制",
                         L"程序仍在托盘运行并继续调速，右键图标可退出。");
            g_balloon_shown = true;
        }
        return 0;

    case WM_ENDSESSION:
        if (wp) { // system is really shutting down: hand the fans back
            finish_curve_updates(hwnd);
            stop_curve_update_worker();
            stop_aux_worker();
            stop_engine_worker();
            g_engine.stop();
        }
        return 0;

    case WM_DESTROY:
        ::KillTimer(hwnd, 1);
        g_curve_notify_window.store(nullptr);
        g_aux_hwnd.store(nullptr);
        if (g_kbd_hook) {
            ::UnhookWindowsHookEx(g_kbd_hook);
            g_kbd_hook = nullptr;
        }
        g_main_window = nullptr;
        ::PostQuitMessage(0);
        return 0;
    }
    return ::DefWindowProcW(hwnd, msg, wp, lp);
}

std::wstring machine_name() {
    std::wstring vendor = read_bios_string(L"SystemManufacturer");
    std::wstring product = read_bios_string(L"SystemProductName");
    if (vendor.empty())
        return product;
    if (product.empty())
        return vendor;
    return vendor + L" " + product;
}

bool has_arg(const wchar_t* arg) {
    int argc = 0;
    LPWSTR* argv = ::CommandLineToArgvW(::GetCommandLineW(), &argc);
    bool found = false;
    for (int i = 1; argv && i < argc; ++i) {
        if (_wcsicmp(argv[i], arg) == 0)
            found = true;
    }
    if (argv)
        ::LocalFree(argv);
    return found;
}

std::wstring current_exe_path() {
    std::wstring buf(MAX_PATH, L'\0');
    for (;;) {
        const DWORD n =
            ::GetModuleFileNameW(nullptr, buf.data(), static_cast<DWORD>(buf.size()));
        if (n == 0)
            return {};
        if (n < buf.size()) {
            buf.resize(n);
            return buf;
        }
        buf.resize(buf.size() * 2);
    }
}

// config.toml lives next to the exe. When that folder is read-only (the
// program was dropped into Program Files) but has no config yet, fall back to
// %LOCALAPPDATA%\ClevoFanControl. Main and /probe share this resolution so the
// probe inspects the same backend and temperature source as the main app.
std::wstring resolve_config_path() {
    std::wstring path = (cfc::exe_dir() / L"config.toml").wstring();
    std::error_code ec;
    if (!std::filesystem::exists(path, ec) && !cfc::dir_writable(cfc::exe_dir()))
        path = (cfc::data_dir() / L"config.toml").wstring();
    return path;
}

struct ScopeExit {
    std::function<void()> fn;
    ~ScopeExit() {
        if (fn)
            fn();
    }
};

// /probe: read every sensor once and report, without touching fan duty. This is
// the safe first run on a machine whose EC differs from the one the project was
// verified on: it proves the driver loads, the EC answers and the MSRs read, and
// it never writes a duty value (after init it explicitly hands both fans back to
// EC auto, because some backends switch the EC into a manual fan mode on init).
// It only runs while holding the single-instance mutex, so it can never race a
// running tray instance over the EC.
int run_probe() {
    // Never share the production cfc.log: init_log rotates files and a second
    // process rotating cfc.log would split the running instance's log stream.
    cfc::init_log(cfc::to_utf8(cfc::data_dir() / L"cfc-probe.log"));
    ScopeExit cleanup{[] {
        cfc::pch::shutdown();
        cfc::shutdown_log();
    }};
    cfc::logf("probe: {} mode", cfc::simulation_mode() ? "simulation" : "hardware");

    std::wstring report;
    auto line = [&](const std::wstring& text) {
        report += text;
        report += L"\r\n";
        cfc::logf("probe: {}", cfc::to_utf8(text));
    };

    std::string backend = "auto", temp_backend = "auto", cpu_source = "auto";
    if (auto c = cfc::load_config(cfc::to_utf8(resolve_config_path()))) {
        backend = c->ec_backend;
        temp_backend = c->temp_source;
        cpu_source = c->cpu_temp_source;
    }

    auto ec = cfc::simulation_mode() ? cfc::make_sim_ec() : cfc::make_real_ec(backend);
    std::string err;
    if (!ec->init(&err)) {
        line(L"[失败] 驱动/EC：" + cfc::to_utf16(err));
        ::MessageBoxW(nullptr, report.c_str(), kAppName, MB_ICONERROR | MB_OK);
        return 1;
    }
    line(L"[通过] 驱动/EC：" + cfc::to_utf16(ec->backend()));
    const auto restore_probe_auto = [&] {
        const int r1 = ec->set_auto(1);
        const int r2 = ec->set_auto(2);
        if (r1 == 0 && r2 == 0) {
            line(L"[信息] 已恢复 EC 自动控制");
            return true;
        }
        const auto accepted = [](int r) { return r == 0 || r == cfc::kEcAutoUnconfirmed; };
        if (accepted(r1) && accepted(r2)) {
            line(L"[警告] 探测后 EC 已接受自动控制指令，但读回仍是手动占空比，"
                 L"未能确认已恢复自动；请检查风扇转速/噪音");
            return false;
        }
        line(L"[失败] 探测后恢复 EC 自动控制失败，请立即检查风扇");
        return false;
    };

    auto sensors = cfc::simulation_mode() ? cfc::make_sim_sensors()
                                          : cfc::make_real_sensors(cpu_source, temp_backend);
    if (!sensors->open(&err)) {
        line(L"[失败] 传感器：" + cfc::to_utf16(err));
        restore_probe_auto();
        ::MessageBoxW(nullptr, report.c_str(), kAppName, MB_ICONERROR | MB_OK);
        return 1;
    }
    line(L"[通过] 传感器已打开");

    // Raw MSR state: lets the user compare against HWiNFO/Core Temp without
    // guessing which sensor this program picked.
    const std::string temp_debug = sensors->cpu_temp_debug();
    if (!temp_debug.empty())
        line(L"温度诊断：" + cfc::to_utf16(temp_debug));

    // PCH (southbridge) is display-only: this never touches fan duty.
    if (!cfc::simulation_mode()) {
        int pch_c = 0;
        std::string pch_why;
        if (cfc::pch::read(&pch_c, &pch_why))
            line(L"[通过] PCH 温度：" + std::to_wstring(pch_c) + L" °C");
        else
            line(L"[信息] PCH 温度不可用：" + cfc::to_utf16(pch_why));

        std::vector<cfc::disk::DiskTemp> disks;
        std::string disk_why;
        if (cfc::disk::read_all(&disks, &disk_why, 500)) {
            for (const auto& d : disks)
                line(L"[通过] 硬盘" + std::to_wstring(d.index) + L" 温度：" +
                     std::to_wstring(d.celsius) + L" °C " + d.model);
        } else {
            line(L"[信息] 硬盘温度不可用：" + cfc::to_utf16(disk_why));
        }
    }

    // Two energy samples one second apart give a real package power figure.
    auto e1 = sensors->cpu_energy_uj();
    ::Sleep(1000);
    auto e2 = sensors->cpu_energy_uj();
    const int temp = sensors->cpu_temp_c().value_or(-1);
    line(L"CPU 温度：" + (temp >= 0 ? wfmt(L"%d °C", temp) : std::wstring(L"不可用")));
    if (e1 && e2 && *e2 > *e1)
        line(wfmt(L"CPU 功耗：%.1f W", static_cast<double>(*e2 - *e1) / 1e6));
    else
        line(L"CPU 功耗：不可用");

    cfc::GpuMeter meter{};
    const auto gpu_presence = sensors->gpu_presence();
    if (gpu_presence == cfc::GpuPresence::Absent) {
        line(L"GPU：未检测到（风扇 2 将使用 [gpu_cpu_only] 曲线）");
    } else {
        if (gpu_presence == cfc::GpuPresence::Unknown) {
            line(L"[警告] GPU：检测超时、驱动不可用或 NVML 初始化失败，状态未知"
                 L"（风扇 2 将采用保守策略：读数成功前强制 100%，连续失败后交还 EC 自动控制）");
        }
        const auto gpu_status = sensors->gpu_meter(&meter);
        if (gpu_status == cfc::QueryStatus::Ok) {
            const std::wstring prefix = gpu_presence == cfc::GpuPresence::Unknown
                                            ? L"GPU（检测异常但仍可读取）："
                                            : L"GPU：";
            line(prefix + wfmt(L"%d °C / %.1f W / %d%%", meter.temp_c, meter.power_w, meter.util_pct));
        } else if (gpu_status == cfc::QueryStatus::Timeout) {
            line(L"[失败] GPU：读数超时（底层驱动调用可能卡死）");
        } else {
            line(L"[失败] GPU：读数失败");
        }
    }

    int rpm1 = -1;
    int rpm2 = -1;
    if (!ec->supports_rpm())
        line(L"风扇转速：当前 EC 后端不提供可安全读取的转速通道（界面显示 --）");
    else if (ec->read_rpms(&rpm1, &rpm2))
        line(wfmt(L"风扇转速：1 = %d RPM，2 = %d RPM", rpm1, rpm2));
    else
        line(L"风扇转速：读取失败");
    line(L"自检不写入风扇占空比，程序即将退出。");

    const bool restored = restore_probe_auto();
    ::MessageBoxW(nullptr, report.c_str(), kAppName, MB_ICONINFORMATION | MB_OK);
    return restored ? 0 : 1;
}

} // namespace

int WINAPI wWinMain(HINSTANCE inst, HINSTANCE, LPWSTR, int) {
    // Restrict implicit DLL resolution to System32 before anything can load a
    // DLL. This closes the "drop a fake nvml.dll next to cfc.exe" elevation
    // path, and also covers delay-loaded dependencies of absolute-path DLLs
    // such as InsydeDCHU.dll.
    ::SetDefaultDllDirectories(LOAD_LIBRARY_SEARCH_SYSTEM32);
    g_inst = inst;

    INITCOMMONCONTROLSEX icc{};
    icc.dwSize = sizeof(icc);
    icc.dwICC = ICC_STANDARD_CLASSES;
    ::InitCommonControlsEx(&icc);

    const bool sim = has_arg(L"/sim");
    cfc::set_simulation_mode(sim);
    const bool autostart = has_arg(L"/autostart");
    const bool probe = has_arg(L"/probe");

    ::SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);

    // Requesting elevation directly removes the extra "是否以管理员身份重新启动"
    // dialog this program used to show: double-clicking gives the regular UAC
    // prompt, and cancelling it simply exits.
    if (!sim && !cfc::is_admin()) {
        cfc::relaunch_elevated();
        return 0;
    }

    // Simulation is a hardware-free preview and may coexist with one normal
    // hardware instance. Both kinds still have their own single-instance guard.
    // The lock is taken before /probe as well: a probe running beside the tray
    // app would open the same EC, hand the fans back to EC auto and leave the
    // steady-state controller believing it still owns manual duty.
    const wchar_t* window_class = sim ? kSimClassName : kClassName;
    HANDLE mutex = nullptr;
    DWORD mutex_err = ERROR_SUCCESS;
    const wchar_t* primary_name = sim ? kSimMutexName : kMutexName;
    const wchar_t* fallback_name = sim ? kSimMutexNameLocal : kMutexNameLocal;
    mutex = ::CreateMutexW(nullptr, FALSE, primary_name);
    mutex_err = ::GetLastError();
    if (!mutex) {
        // No SeCreateGlobalPrivilege (standard token): fall back to the
        // session-local name so the app still starts single-instanced.
        mutex = ::CreateMutexW(nullptr, FALSE, fallback_name);
        mutex_err = ::GetLastError();
    }
    if (mutex && mutex_err == ERROR_ALREADY_EXISTS) {
        if (probe) {
            ::MessageBoxW(nullptr,
                          L"主程序正在运行。为避免抢占风扇控制权，自检已取消；"
                          L"如需自检请先退出托盘主程序。",
                          kAppName, MB_ICONWARNING | MB_OK);
        } else {
            // The first instance may still be creating its window (e.g. while
            // starting up); wait briefly for it instead of exiting silently.
            HWND existing = nullptr;
            for (int i = 0; i < 30 && !(existing = ::FindWindowW(window_class, nullptr)); ++i)
                ::Sleep(100);
            if (existing)
                ::PostMessageW(existing, WM_SHOW_WINDOW, 0, 0);
            else
                ::MessageBoxW(nullptr, L"程序已经在运行（正在启动或最小化到托盘）。", kAppName,
                              MB_ICONINFORMATION | MB_OK);
        }
        if (mutex)
            ::CloseHandle(mutex);
        return probe ? 1 : 0;
    }

    if (probe) {
        const int rc = run_probe();
        if (mutex)
            ::CloseHandle(mutex);
        return rc;
    }

    g_exe_path = current_exe_path();
    if (g_exe_path.empty())
        g_exe_path = (cfc::exe_dir() / L"cfc.exe").wstring();
    g_config_path = resolve_config_path();
    g_curve_path = (std::filesystem::path(g_config_path).parent_path() / L"curve.toml").wstring();

    cfc::init_log(cfc::to_utf8(cfc::data_dir() / L"cfc.log"));
    cfc::logf("ClevoFanControl Windows starting ({} mode)", sim ? "simulation" : "hardware");

    g_machine = machine_name();

    {
        HDC screen = ::GetDC(nullptr);
        g_scale = ::GetDeviceCaps(screen, LOGPIXELSX) / 96.0f;
        ::ReleaseDC(nullptr, screen);
        // Keep the fixed main-window layout inside the work area even on
        // 1366x768 @ 150% (client height 456 DIP plus caption/borders).
        RECT work{};
        if (::SystemParametersInfoW(SPI_GETWORKAREA, 0, &work, 0)) {
            const float by_h = (work.bottom - work.top - 72) /
                               static_cast<float>(280 + card_height_dip());
            const float by_w = (work.right - work.left - 40) / 600.0f;
            if (by_h > 0.5f && g_scale > by_h)
                g_scale = by_h;
            if (by_w > 0.5f && g_scale > by_w)
                g_scale = by_w;
        }
    }

    g_icon = static_cast<HICON>(
        ::LoadImageW(inst, MAKEINTRESOURCEW(1), IMAGE_ICON, s(32), s(32), LR_DEFAULTCOLOR));
    if (!g_icon)
        g_icon = ::LoadIconW(nullptr, IDI_APPLICATION);

    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = wnd_proc;
    wc.hInstance = inst;
    wc.hIcon = g_icon;
    wc.hIconSm = g_icon;
    wc.hCursor = ::LoadCursorW(nullptr, IDC_ARROW);
    wc.lpszClassName = window_class;
    wc.style = CS_HREDRAW | CS_VREDRAW;
    ::RegisterClassExW(&wc);

    // Fixed-size window: the cards are laid out for a known client area.
    RECT rc{0, 0, s(600), s(280 + card_height_dip())};
    ::AdjustWindowRectEx(&rc, WS_OVERLAPPEDWINDOW & ~WS_MAXIMIZEBOX & ~WS_THICKFRAME, FALSE, 0);
    HWND hwnd = ::CreateWindowExW(0, window_class, kAppName,
                                  (WS_OVERLAPPEDWINDOW & ~WS_MAXIMIZEBOX & ~WS_THICKFRAME),
                                  CW_USEDEFAULT, CW_USEDEFAULT, rc.right - rc.left,
                                  rc.bottom - rc.top, nullptr, nullptr, inst, nullptr);
    if (!hwnd) {
        ::MessageBoxW(nullptr, L"无法创建主窗口。", kAppName, MB_ICONERROR | MB_OK);
        cfc::shutdown_log();
        if (mutex)
            ::CloseHandle(mutex);
        return 1;
    }

    if (!autostart)
        ::ShowWindow(hwnd, SW_SHOW);
    if (g_display)
        g_display->set_visible(!autostart);
    ::UpdateWindow(hwnd);

    MSG msg{};
    while (::GetMessageW(&msg, nullptr, 0, 0) > 0) {
        ::TranslateMessage(&msg);
        ::DispatchMessageW(&msg);
    }

    stop_curve_update_worker();
    stop_aux_worker();
    stop_engine_worker();
    g_engine.stop();
    if (g_display)
        g_display->stop();
    cfc::pch::shutdown();
    cfc::shutdown_log();
    if (mutex)
        ::CloseHandle(mutex);
    return 0;
}
