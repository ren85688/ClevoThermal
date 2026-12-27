// Fan curve editor: draggable temperature -> speed graph, an editable table for
// fixed temperature rows, and the curve-mode tuning settings.
//
// The window is modal (the main window is disabled while it is open) because it
// edits a file the running engine has already loaded; saving reloads the engine
// after the dialog closes.

#include "curve_ui.hpp"

#include "curve.hpp"
#include "log.hpp"
#include "platform.hpp"

#include <windows.h>
#include <commctrl.h>
#include <uxtheme.h>
#include <windowsx.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cwchar>
#include <string>

namespace cfc {
namespace {

constexpr wchar_t kClass[] = L"CfcCurveWnd";
constexpr wchar_t kTitle[] = L"风扇曲线";

constexpr int ID_SAFETY = 4002;
constexpr int ID_SAVE = 4003;
constexpr int ID_DEFAULT = 4004;
constexpr int ID_CANCEL = 4005;
constexpr int ID_INTERVAL = 4006;
constexpr int ID_TRANSITION = 4007;
constexpr int ID_RPM = 4008;
constexpr int ID_POWER = 4009;
constexpr int ID_UP = 4010;
constexpr int ID_DOWN = 4011;
constexpr int ID_RATE = 4012;
constexpr int ID_CHK_PCH = 4013;
constexpr int ID_CHK_DISK = 4014;
constexpr int ID_EDIT_PCH = 4015;
constexpr int ID_EDIT_DISK = 4016;
constexpr int ID_FAN_ASSIST = 4017;
constexpr int ID_FORCE_COOLING = 4018;
constexpr int ID_ASSIST_CPU_GPU = 4019;
constexpr int ID_ASSIST_GPU_CPU = 4020;
constexpr int ID_UP_CONFIRM = 4021;
constexpr int ID_TABLE_BASE = 6000; // + row*2 + column (0 = CPU, 1 = GPU)
constexpr int ID_POLICY_BASE = 7000;

enum class PolicyField : int {
    CpuTempTrigger,
    GpuTempTrigger,
    CpuDutyTrigger,
    GpuDutyTrigger,
    GpuAssistMaxTemp,
    CpuAssistMaxTemp,
    CpuToGpuLevel1,
    CpuToGpuLevel2,
    CpuToGpuLevel3,
    GpuToCpuLevel1,
    GpuToCpuLevel2,
    GpuToCpuLevel3,
    Level2Duty,
    Level3Duty,
    AssistTriggerDelay,
    AssistReleaseDelay,
    AssistHysteresis,
    ForceTargetTemp,
    Count,
};

int policy_id(PolicyField field) {
    return ID_POLICY_BASE + static_cast<int>(field);
}

// The graph spans the full temperature range accepted by curve.toml (0-120 C)
// so hand-written points below 30 or above 100 stay visible and draggable;
// the safety temperature keeps its own validated range (30-120 C).
constexpr int kTempMin = 0;
constexpr int kTempMax = 120;
constexpr int kSafetyMin = 30;
constexpr int kSafetyMax = 120;
// Fixed table rows (kCurveTableRows / kCurveTableTemps) live in curve.hpp so
// point-capacity accounting in curve.cpp and the editor use the same table.

constexpr COLORREF kBg = RGB(246, 247, 249);
constexpr COLORREF kCard = RGB(255, 255, 255);
constexpr COLORREF kBorder = RGB(223, 227, 232);
constexpr COLORREF kText = RGB(31, 35, 40);
constexpr COLORREF kMuted = RGB(106, 115, 125);
constexpr COLORREF kAccent = RGB(15, 108, 189);
constexpr COLORREF kGrid = RGB(233, 236, 240);
constexpr COLORREF kSafety = RGB(198, 40, 40);

struct Editor {
    ~Editor() {
        if (font_title)
            ::DeleteObject(font_title);
        if (font_body)
            ::DeleteObject(font_body);
        if (font_small)
            ::DeleteObject(font_small);
    }

    HWND hwnd = nullptr;
    HWND owner = nullptr;
    std::wstring path;
    Curves curves;
    int tab = 0; // 0 = CPU, 1 = GPU
    int drag = -1;
    int hover = -1;
    POINT mouse{};
    bool saved = false;
    bool updating_table = false;
    int page = 0; // 0 = curves + Force Cooling, 1 = Fan Assist settings

    HWND edit_safety = nullptr;
    HWND edit_interval = nullptr;
    HWND edit_transition = nullptr;
    HWND edit_up_confirm = nullptr;
    HWND edit_up = nullptr;
    HWND edit_down = nullptr;
    HWND chk_rpm = nullptr;
    HWND chk_power = nullptr;
    HWND chk_rate = nullptr;
    HWND chk_pch = nullptr;
    HWND chk_disk = nullptr;
    HWND chk_assist = nullptr;
    HWND chk_force = nullptr;
    HWND chk_assist_cpu_gpu = nullptr;
    HWND chk_assist_gpu_cpu = nullptr;
    HWND edit_pch = nullptr;
    HWND edit_disk = nullptr;
    HWND static_pch_unit = nullptr;
    HWND static_disk_unit = nullptr;
    HWND policy_edits[static_cast<int>(PolicyField::Count)]{};
    HWND table_cpu[kCurveTableRows]{};
    HWND table_gpu[kCurveTableRows]{};

    HFONT font_title = nullptr;
    HFONT font_body = nullptr;
    HFONT font_small = nullptr;

    RECT graph{};
};

struct PolicyEditSpec {
    PolicyField field;
    int y;
    int edit_x;
    int edit_w;
    const wchar_t* label;
    const wchar_t* unit;
    const wchar_t* description;
    int FanAssistConfig::* assist_member;
    int ForceCoolingConfig::* force_member;
};

constexpr PolicyEditSpec kPolicyEdits[] = {
    {PolicyField::CpuTempTrigger, 164, 194, 56, L"CPU 热源触发温度", L"°C",
     L"CPU 热源达到此温度，才允许 CPU→GPU 联动。",
     &FanAssistConfig::cpu_temp_trigger, nullptr},
    {PolicyField::GpuTempTrigger, 188, 194, 56, L"GPU 热源触发温度", L"°C",
     L"GPU 热源达到此温度，才允许 GPU→CPU 联动。",
     &FanAssistConfig::gpu_temp_trigger, nullptr},
    {PolicyField::CpuDutyTrigger, 212, 194, 56, L"CPU 目标触发", L"%",
     L"CPU 风扇未辅助目标达到此百分比，才允许辅助 GPU 风扇。",
     &FanAssistConfig::cpu_duty_trigger, nullptr},
    {PolicyField::GpuDutyTrigger, 236, 194, 56, L"GPU 目标触发", L"%",
     L"GPU 风扇未辅助目标达到此百分比，才允许辅助 CPU 风扇。",
     &FanAssistConfig::gpu_duty_trigger, nullptr},
    {PolicyField::GpuAssistMaxTemp, 260, 194, 56, L"GPU 辅助温度上限", L"°C",
     L"CPU→GPU 联动时，GPU 温度不得高于此值。",
     &FanAssistConfig::gpu_assist_max_temp, nullptr},
    {PolicyField::CpuAssistMaxTemp, 284, 194, 56, L"CPU 辅助温度上限", L"°C",
     L"GPU→CPU 联动时，CPU 温度不得高于此值。",
     &FanAssistConfig::cpu_assist_max_temp, nullptr},
    {PolicyField::CpuToGpuLevel1, 340, 194, 56, L"CPU→GPU 一档补偿", L"%",
     L"CPU 目标在触发值至二档目标之间时，GPU 风扇额外增加的 PWM。",
     &FanAssistConfig::cpu_to_gpu_level1, nullptr},
    {PolicyField::CpuToGpuLevel2, 364, 194, 56, L"CPU→GPU 二档补偿", L"%",
     L"CPU 目标达到「二档目标」时，GPU 风扇额外增加的 PWM。",
     &FanAssistConfig::cpu_to_gpu_level2, nullptr},
    {PolicyField::CpuToGpuLevel3, 388, 194, 56, L"CPU→GPU 三档补偿", L"%",
     L"CPU 目标达到「三档目标」时，GPU 风扇额外增加的 PWM。",
     &FanAssistConfig::cpu_to_gpu_level3, nullptr},
    {PolicyField::GpuToCpuLevel1, 412, 194, 56, L"GPU→CPU 一档补偿", L"%",
     L"GPU 目标在触发值至二档目标之间时，CPU 风扇额外增加的 PWM。",
     &FanAssistConfig::gpu_to_cpu_level1, nullptr},
    {PolicyField::GpuToCpuLevel2, 436, 194, 56, L"GPU→CPU 二档补偿", L"%",
     L"GPU 目标达到「二档目标」时，CPU 风扇额外增加的 PWM。",
     &FanAssistConfig::gpu_to_cpu_level2, nullptr},
    {PolicyField::GpuToCpuLevel3, 460, 194, 56, L"GPU→CPU 三档补偿", L"%",
     L"GPU 目标达到「三档目标」时，CPU 风扇额外增加的 PWM。",
     &FanAssistConfig::gpu_to_cpu_level3, nullptr},
    {PolicyField::Level2Duty, 484, 194, 56, L"二档目标", L"%",
     L"主风扇未辅助目标达到此百分比时，进入第二档补偿。",
     &FanAssistConfig::level2_duty, nullptr},
    {PolicyField::Level3Duty, 508, 194, 56, L"三档目标", L"%",
     L"主风扇未辅助目标达到此百分比时，进入第三档补偿。",
     &FanAssistConfig::level3_duty, nullptr},
    {PolicyField::AssistTriggerDelay, 564, 194, 56, L"联动触发延迟", L"ms",
     L"条件持续满足这么久后才开启联动；0 为立即开启。",
     &FanAssistConfig::trigger_delay_ms, nullptr},
    {PolicyField::AssistReleaseDelay, 588, 194, 56, L"联动解除延迟", L"ms",
     L"条件解除后继续保持联动这么久再关闭；0 为立即关闭。",
     &FanAssistConfig::release_delay_ms, nullptr},
    {PolicyField::AssistHysteresis, 612, 194, 56, L"联动回差", L"°C/%",
     L"主目标/主热源低于触发值，或辅助温度高于上限，达到此回差后才计入解除。",
     &FanAssistConfig::release_hysteresis, nullptr},
    {PolicyField::ForceTargetTemp, 632, 384, 48, nullptr, L"°C", nullptr,
     nullptr, &ForceCoolingConfig::target_temp},
};

float g_scale = 1.0f;
bool g_class_registered = false;

int s(int v) { return static_cast<int>(std::lround(v * g_scale)); }

RECT page_tab_rect(int page) {
    if (page == 0)
        return {s(716), s(12), s(848), s(44)};
    return {s(858), s(12), s(958), s(44)};
}

HFONT make_font(int px, int weight) {
    return CreateFontW(-s(px), 0, 0, 0, weight, FALSE, FALSE, FALSE, DEFAULT_CHARSET,
                       OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY,
                       DEFAULT_PITCH | FF_DONTCARE, L"Microsoft YaHei UI");
}

void fill_round(HDC dc, RECT r, int radius, COLORREF fill, COLORREF border) {
    HBRUSH brush = CreateSolidBrush(fill);
    HPEN pen = CreatePen(PS_SOLID, 1, border);
    HGDIOBJ ob = SelectObject(dc, brush);
    HGDIOBJ op = SelectObject(dc, pen);
    RoundRect(dc, r.left, r.top, r.right, r.bottom, radius, radius);
    SelectObject(dc, ob);
    SelectObject(dc, op);
    DeleteObject(brush);
    DeleteObject(pen);
}

void text(HDC dc, const std::wstring& str, RECT r, HFONT font, COLORREF color, UINT flags) {
    SetBkMode(dc, TRANSPARENT);
    SetTextColor(dc, color);
    HGDIOBJ old = SelectObject(dc, font);
    DrawTextW(dc, str.c_str(), static_cast<int>(str.size()), &r, flags);
    SelectObject(dc, old);
}

RECT tab_rect(int tab) {
    const int y = s(80);
    if (tab == 0)
        return {s(24), y, s(104), y + s(32)};
    return {s(112), y, s(192), y + s(32)};
}

RECT graph_rect() { return {s(72), s(132), s(716), s(466)}; }

// Points may sit exactly on the graph border (100 C / 100%), so hit-testing uses
// a slightly inflated rectangle. Without this a corner point could not be picked
// up again after being dragged there, because PtInRect rejects the edge itself.
RECT graph_hit_rect(const RECT& g) {
    return {g.left - s(12), g.top - s(12), g.right + s(12), g.bottom + s(12)};
}

int temp_to_x(const RECT& g, int temp) {
    const double t = (std::clamp(temp, kTempMin, kTempMax) - kTempMin) /
                     static_cast<double>(kTempMax - kTempMin);
    return g.left + static_cast<int>(t * (g.right - g.left));
}

int speed_to_y(const RECT& g, int speed) {
    const double v = std::clamp(speed, 0, 100) / 100.0;
    return g.bottom - static_cast<int>(v * (g.bottom - g.top));
}

int x_to_temp(const RECT& g, int x) {
    const double t = (x - g.left) / static_cast<double>(g.right - g.left);
    return kTempMin + static_cast<int>(std::lround(t * (kTempMax - kTempMin)));
}

int y_to_speed(const RECT& g, int y) {
    const double v = (g.bottom - y) / static_cast<double>(g.bottom - g.top);
    return static_cast<int>(std::lround(v * 100));
}

FanCurve& current_curve(Editor& ed) { return ed.tab == 0 ? ed.curves.cpu : ed.curves.gpu; }

int point_at(Editor& ed, int x, int y) {
    const RECT& g = ed.graph;
    const auto& pts = current_curve(ed).points;
    for (std::size_t i = 0; i < pts.size(); i++) {
        const int px = temp_to_x(g, pts[i].first);
        const int py = speed_to_y(g, pts[i].second);
        const int dx = px - x;
        const int dy = py - y;
        if (dx * dx + dy * dy <= s(11) * s(11))
            return static_cast<int>(i);
    }
    return -1;
}

bool in_graph_hit(const Editor& ed, int x, int y) {
    RECT r = graph_hit_rect(ed.graph);
    return ::PtInRect(&r, {x, y}) != 0;
}

void set_edit_int(HWND edit, int value) {
    wchar_t buf[16];
    swprintf(buf, 16, L"%d", value);
    ::SetWindowTextW(edit, buf);
}

int get_edit_int(HWND edit) {
    wchar_t buf[16]{};
    ::GetWindowTextW(edit, buf, 16);
    return _wtoi(buf);
}

int policy_value(const Curves& curves, const PolicyEditSpec& spec) {
    return spec.assist_member ? curves.fan_assist.*(spec.assist_member)
                              : curves.force_cooling.*(spec.force_member);
}

void set_policy_value(Curves& curves, const PolicyEditSpec& spec, int value) {
    if (spec.assist_member)
        curves.fan_assist.*(spec.assist_member) = value;
    else
        curves.force_cooling.*(spec.force_member) = value;
}

void update_safety_edit(Editor& ed) {
    set_edit_int(ed.edit_safety, current_curve(ed).safety_temp);
}

// The safety temperature field is shared between the CPU and GPU tabs. Before
// switching tabs (or saving), fold a valid draft back into the outgoing tab's
// curve so an unsaved edit is not silently discarded.
void commit_safety_draft(Editor& ed) {
    const int safety = get_edit_int(ed.edit_safety);
    if (safety >= kSafetyMin && safety <= kSafetyMax)
        current_curve(ed).safety_temp = safety;
}

void refresh_table(Editor& ed) {
    ed.curves.cpu.rebuild_cache();
    ed.curves.gpu.rebuild_cache();
    // The programmatic text update would otherwise fire EN_CHANGE for every cell
    // and re-apply values while the table is being rebuilt.
    ed.updating_table = true;
    for (int row = 0; row < kCurveTableRows; row++) {
        const int temp = kCurveTableTemps[row];
        set_edit_int(ed.table_cpu[row], ed.curves.cpu.speed_at(temp));
        set_edit_int(ed.table_gpu[row], ed.curves.gpu.speed_at(temp));
    }
    ed.updating_table = false;
}

// Applies one table cell to its curve. Editing an existing temperature updates
// the point; editing a row whose temperature is not a node yet inserts it only
// if capacity (including the remaining fixed table rows that save will insert)
// stays within kMaxCurvePoints. Returns false when the insertion was refused.
bool apply_cell(Editor& ed, int row, bool gpu, bool notify) {
    if (row < 0 || row >= kCurveTableRows)
        return true;
    // Resolve the control by ID instead of trusting the cached handle: the value
    // that matters is what the visible edit box holds right now.
    HWND edit = ::GetDlgItem(ed.hwnd, ID_TABLE_BASE + row * 2 + (gpu ? 1 : 0));
    if (!edit)
        return true;
    const int value = std::clamp(get_edit_int(edit), 0, 100);
    FanCurve& curve = gpu ? ed.curves.gpu : ed.curves.cpu;
    if (!set_curve_point_checked(curve, kCurveTableTemps[row], value)) {
        if (notify) {
            ::MessageBoxW(ed.hwnd,
                          L"曲线最多 32 个点，且 45–90 °C 的 10 个表格固定温度必须作为节点保留在曲线中。\n"
                          L"当前已没有空余节点，请先在图上右键删除一个节点，再修改此表格。",
                          kTitle, MB_ICONWARNING | MB_OK);
            refresh_table(ed); // revert the rejected cell to the curve's real value
            ::InvalidateRect(ed.hwnd, nullptr, FALSE);
        }
        return false;
    }
    ::InvalidateRect(ed.hwnd, nullptr, FALSE);
    return true;
}

bool apply_all_cells(Editor& ed) {
    bool all_applied = true;
    for (int row = 0; row < kCurveTableRows; row++) {
        if (!apply_cell(ed, row, false, false))
            all_applied = false;
        if (!apply_cell(ed, row, true, false))
            all_applied = false;
    }
    return all_applied;
}

// Hover and drag preview. Drawn last so the table panel cannot cover it, and
// clamped to the graph rectangle so it never runs under the table on the right.
void draw_preview(HDC dc, Editor& ed) {
    const int preview = ed.drag >= 0 ? ed.drag : ed.hover;
    if (preview < 0)
        return;
    const FanCurve& curve = current_curve(ed);
    if (preview >= static_cast<int>(curve.points.size()))
        return;

    const auto& p = curve.points[preview];
    const std::wstring label = std::to_wstring(p.first) + L"°C → " +
                               std::to_wstring(p.second) + L"%";
    const int ax = ed.drag >= 0 ? ed.mouse.x : temp_to_x(ed.graph, p.first);
    const int ay = ed.drag >= 0 ? ed.mouse.y : speed_to_y(ed.graph, p.second);

    const RECT& g = ed.graph;
    const int w = s(92);
    const int h = s(20);
    int x = ax + s(10);
    int y = ay - h - s(8);
    if (x + w > g.right - s(4))
        x = ax - s(10) - w;
    if (x < g.left + s(4))
        x = g.left + s(4);
    if (y < g.top + s(4))
        y = ay + s(12);
    if (y + h > g.bottom - s(4))
        y = g.bottom - s(4) - h;

    RECT box{x, y, x + w, y + h};
    fill_round(dc, box, s(4), RGB(31, 35, 40), RGB(31, 35, 40));
    text(dc, label, box, ed.font_small, RGB(255, 255, 255),
         DT_CENTER | DT_SINGLELINE | DT_VCENTER | DT_NOPREFIX);
}

void draw_graph(HDC dc, Editor& ed) {
    const RECT g = ed.graph;
    fill_round(dc, g, s(8), kCard, kBorder);

    HPEN grid = CreatePen(PS_SOLID, 1, kGrid);
    HGDIOBJ old_pen = SelectObject(dc, grid);

    for (int t = kTempMin; t <= kTempMax; t += 10) {
        const int x = temp_to_x(g, t);
        ::MoveToEx(dc, x, g.top, nullptr);
        ::LineTo(dc, x, g.bottom);
        RECT label{x - s(18), g.bottom + s(4), x + s(18), g.bottom + s(22)};
        text(dc, std::to_wstring(t), label, ed.font_small, kMuted,
             DT_CENTER | DT_SINGLELINE | DT_TOP | DT_NOPREFIX);
    }
    for (int v = 0; v <= 100; v += 20) {
        const int y = speed_to_y(g, v);
        ::MoveToEx(dc, g.left, y, nullptr);
        ::LineTo(dc, g.right, y);
        RECT label{g.left - s(44), y - s(9), g.left - s(8), y + s(9)};
        text(dc, std::to_wstring(v) + L"%", label, ed.font_small, kMuted,
             DT_RIGHT | DT_SINGLELINE | DT_VCENTER | DT_NOPREFIX);
    }
    SelectObject(dc, old_pen);
    DeleteObject(grid);

    const FanCurve& curve = current_curve(ed);
    if (curve.safety_temp >= kTempMin && curve.safety_temp <= kTempMax) {
        HPEN dash = CreatePen(PS_DOT, 1, kSafety);
        old_pen = SelectObject(dc, dash);
        const int x = temp_to_x(g, curve.safety_temp);
        ::MoveToEx(dc, x, g.top, nullptr);
        ::LineTo(dc, x, g.bottom);
        SelectObject(dc, old_pen);
        DeleteObject(dash);

        // The safety caption lives on the temperature axis, so it cannot collide
        // with the point readout that used to sit in the top-right corner.
        RECT label{x - s(48), g.bottom + s(24), x + s(48), g.bottom + s(44)};
        text(dc, L"安全 " + std::to_wstring(curve.safety_temp) + L"°C", label, ed.font_small,
             kSafety, DT_CENTER | DT_SINGLELINE | DT_TOP | DT_NOPREFIX);
    }

    if (curve.points.size() >= 2) {
        // Draw the same monotone cubic the control loop uses, sampled every two
        // pixels, so the graph is a smooth curve and not a polyline.
        HPEN pen = CreatePen(PS_SOLID, s(2), kAccent);
        old_pen = SelectObject(dc, pen);
        bool first = true;
        for (int x = g.left; x <= g.right; x += s(2)) {
            const double temp =
                kTempMin + (static_cast<double>(x - g.left) / (g.right - g.left)) *
                               (kTempMax - kTempMin);
            const int y = speed_to_y(g, static_cast<int>(std::lround(curve.speed_at_f(temp))));
            if (first) {
                ::MoveToEx(dc, x, y, nullptr);
                first = false;
            } else {
                ::LineTo(dc, x, y);
            }
        }
        SelectObject(dc, old_pen);
        DeleteObject(pen);
    }

    for (std::size_t i = 0; i < curve.points.size(); i++) {
        const int px = temp_to_x(g, curve.points[i].first);
        const int py = speed_to_y(g, curve.points[i].second);
        const bool active = ed.drag == static_cast<int>(i) || ed.hover == static_cast<int>(i);
        const int r = active ? s(8) : s(6);
        HBRUSH brush = CreateSolidBrush(active ? kAccent : RGB(255, 255, 255));
        HPEN pen = CreatePen(PS_SOLID, s(2), kAccent);
        HGDIOBJ ob = SelectObject(dc, brush);
        HGDIOBJ op = SelectObject(dc, pen);
        Ellipse(dc, px - r, py - r, px + r, py + r);
        SelectObject(dc, ob);
        SelectObject(dc, op);
        DeleteObject(brush);
        DeleteObject(pen);
    }
}

void draw_table(HDC dc, Editor& ed) {
    const RECT panel{s(736), s(80), s(956), s(500)};
    fill_round(dc, panel, s(8), kCard, kBorder);

    RECT title{s(744), s(86), s(948), s(108)};
    text(dc, L"自定义转速（%）", title, ed.font_body, kText,
         DT_LEFT | DT_SINGLELINE | DT_VCENTER | DT_NOPREFIX);

    RECT h1{s(744), s(112), s(796), s(134)};
    RECT h2{s(800), s(112), s(856), s(134)};
    RECT h3{s(864), s(112), s(920), s(134)};
    text(dc, L"温度", h1, ed.font_small, kMuted,
         DT_CENTER | DT_SINGLELINE | DT_VCENTER | DT_NOPREFIX);
    text(dc, L"CPU", h2, ed.font_small, kMuted,
         DT_CENTER | DT_SINGLELINE | DT_VCENTER | DT_NOPREFIX);
    text(dc, L"GPU", h3, ed.font_small, kMuted,
         DT_CENTER | DT_SINGLELINE | DT_VCENTER | DT_NOPREFIX);

    HPEN sep = CreatePen(PS_SOLID, 1, kGrid);
    HGDIOBJ old = SelectObject(dc, sep);
    for (int row = 0; row < kCurveTableRows; row++) {
        const int y = s(140 + row * 30);
        RECT label{s(744), y, s(796), y + s(24)};
        text(dc, std::to_wstring(kCurveTableTemps[row]) + L"°C", label, ed.font_small, kText,
             DT_CENTER | DT_SINGLELINE | DT_VCENTER | DT_NOPREFIX);
        ::MoveToEx(dc, s(740), y + s(27), nullptr);
        ::LineTo(dc, s(952), y + s(27));
    }
    SelectObject(dc, old);
    DeleteObject(sep);
}

void draw_page_tabs(HDC dc, const Editor& ed) {
    for (int page = 0; page < 2; ++page) {
        const RECT r = page_tab_rect(page);
        const bool active = ed.page == page;
        fill_round(dc, r, s(7), active ? kAccent : kCard, active ? kAccent : kBorder);
        text(dc, page == 0 ? L"曲线与冷却" : L"联动辅助", r, ed.font_body,
             active ? RGB(255, 255, 255) : kText,
             DT_CENTER | DT_SINGLELINE | DT_VCENTER | DT_NOPREFIX);
    }
}

void draw_force_row(HDC dc, const Editor& ed) {
    RECT label{s(300), s(632), s(384), s(656)};
    text(dc, L"目标温度", label, ed.font_small, kText,
         DT_LEFT | DT_SINGLELINE | DT_VCENTER | DT_NOPREFIX);
    RECT unit{s(438), s(632), s(472), s(656)};
    text(dc, L"°C", unit, ed.font_small, kMuted,
         DT_LEFT | DT_SINGLELINE | DT_VCENTER | DT_NOPREFIX);
    RECT hint{s(478), s(632), s(956), s(656)};
    text(dc, L"手动开启先检查温度：达到目标才满速；都低于目标自动取消。不会自行开启。", hint,
         ed.font_small, kMuted,
         DT_LEFT | DT_SINGLELINE | DT_VCENTER | DT_END_ELLIPSIS | DT_NOPREFIX);
}

void draw_assist_page(HDC dc, const Editor& ed) {
    const auto section = [&](const wchar_t* label, int y) {
        RECT r{s(24), s(y), s(956), s(y + 20)};
        text(dc, label, r, ed.font_body, kAccent,
             DT_LEFT | DT_SINGLELINE | DT_VCENTER | DT_NOPREFIX);
    };
    RECT h_label{s(24), s(116), s(194), s(136)};
    RECT h_value{s(194), s(116), s(310), s(136)};
    RECT h_desc{s(320), s(116), s(956), s(136)};
    text(dc, L"参数", h_label, ed.font_small, kMuted,
         DT_LEFT | DT_SINGLELINE | DT_VCENTER | DT_NOPREFIX);
    text(dc, L"设置值", h_value, ed.font_small, kMuted,
         DT_LEFT | DT_SINGLELINE | DT_VCENTER | DT_NOPREFIX);
    text(dc, L"说明", h_desc, ed.font_small, kMuted,
         DT_LEFT | DT_SINGLELINE | DT_VCENTER | DT_NOPREFIX);

    section(L"触发条件", 138);
    section(L"分档补偿与目标阈值", 314);
    section(L"延迟与回差", 538);
    for (const auto& spec : kPolicyEdits) {
        if (!spec.assist_member)
            continue;
        RECT label{s(24), s(spec.y), s(190), s(spec.y + 20)};
        RECT unit{s(260), s(spec.y), s(310), s(spec.y + 20)};
        RECT desc{s(320), s(spec.y), s(956), s(spec.y + 20)};
        text(dc, spec.label, label, ed.font_small, kText,
             DT_LEFT | DT_SINGLELINE | DT_VCENTER | DT_NOPREFIX);
        if (spec.unit)
            text(dc, spec.unit, unit, ed.font_small, kMuted,
                 DT_LEFT | DT_SINGLELINE | DT_VCENTER | DT_NOPREFIX);
        text(dc, spec.description, desc, ed.font_small, kMuted,
             DT_LEFT | DT_SINGLELINE | DT_VCENTER | DT_END_ELLIPSIS | DT_NOPREFIX);
    }
}

void paint(HDC dc, Editor& ed, const RECT& rc) {
    // Curves are editor-local copies; rebuild on this UI thread after edits so
    // every speed_at() below is a cache-ready read-only evaluation.
    ed.curves.cpu.rebuild_cache();
    ed.curves.gpu.rebuild_cache();
    HBRUSH bg = CreateSolidBrush(kBg);
    ::FillRect(dc, &rc, bg);
    ::DeleteObject(bg);

    RECT title{s(24), s(12), s(700), s(46)};
    text(dc, ed.page == 0 ? kTitle : L"风扇联动辅助", title, ed.font_title, kText,
         DT_LEFT | DT_SINGLELINE | DT_TOP | DT_NOPREFIX);

    RECT hint{s(24), s(50), s(ed.page == 0 ? 700 : 956), s(72)};
    text(dc,
         ed.page == 0
             ? L"拖动圆点调整；空白处双击添加；右键删除；悬停可预览。"
             : L"仅曲线模式生效：主风扇接近满转且另一侧较凉时，为较凉侧风扇追加 PWM。各项含义见下表。",
         hint, ed.font_small, kMuted, DT_LEFT | DT_SINGLELINE | DT_TOP | DT_NOPREFIX);
    draw_page_tabs(dc, ed);
    if (ed.page == 1) {
        draw_assist_page(dc, ed);
        return;
    }

    // Row 1: safety temperature, sampling interval.
    RECT safety_label{s(24), s(498), s(124), s(522)};
    text(dc, L"安全温度", safety_label, ed.font_small, kText,
         DT_LEFT | DT_SINGLELINE | DT_VCENTER | DT_NOPREFIX);
    RECT safety_unit{s(192), s(498), s(212), s(522)};
    text(dc, L"°C", safety_unit, ed.font_small, kMuted,
         DT_LEFT | DT_SINGLELINE | DT_VCENTER | DT_NOPREFIX);

    RECT interval_label{s(250), s(498), s(330), s(522)};
    text(dc, L"更新间隔", interval_label, ed.font_small, kText,
         DT_LEFT | DT_SINGLELINE | DT_VCENTER | DT_NOPREFIX);
    RECT interval_unit{s(386), s(498), s(404), s(522)};
    text(dc, L"秒", interval_unit, ed.font_small, kMuted,
         DT_LEFT | DT_SINGLELINE | DT_VCENTER | DT_NOPREFIX);

    // Row 2: hysteresis and the two slew rates.
    RECT trans_label{s(24), s(532), s(124), s(556)};
    text(dc, L"过渡温度", trans_label, ed.font_small, kText,
         DT_LEFT | DT_SINGLELINE | DT_VCENTER | DT_NOPREFIX);
    RECT trans_unit{s(192), s(532), s(212), s(556)};
    text(dc, L"°C", trans_unit, ed.font_small, kMuted,
         DT_LEFT | DT_SINGLELINE | DT_VCENTER | DT_NOPREFIX);

    RECT up_label{s(250), s(532), s(294), s(556)};
    text(dc, L"升速", up_label, ed.font_small, kText,
         DT_LEFT | DT_SINGLELINE | DT_VCENTER | DT_NOPREFIX);
    RECT up_unit{s(350), s(532), s(392), s(556)};
    text(dc, L"%/秒", up_unit, ed.font_small, kMuted,
         DT_LEFT | DT_SINGLELINE | DT_VCENTER | DT_NOPREFIX);

    RECT down_label{s(420), s(532), s(464), s(556)};
    text(dc, L"降速", down_label, ed.font_small, kText,
         DT_LEFT | DT_SINGLELINE | DT_VCENTER | DT_NOPREFIX);
    RECT down_unit{s(520), s(532), s(562), s(556)};
    text(dc, L"%/秒", down_unit, ed.font_small, kMuted,
         DT_LEFT | DT_SINGLELINE | DT_VCENTER | DT_NOPREFIX);

    RECT confirm_label{s(744), s(532), s(820), s(556)};
    text(dc, L"升温确认", confirm_label, ed.font_small, kText,
         DT_LEFT | DT_SINGLELINE | DT_VCENTER | DT_NOPREFIX);
    RECT confirm_unit{s(876), s(532), s(900), s(556)};
    text(dc, L"秒", confirm_unit, ed.font_small, kMuted,
         DT_LEFT | DT_SINGLELINE | DT_VCENTER | DT_NOPREFIX);

    for (int tab = 0; tab < 2; tab++) {
        const RECT r = tab_rect(tab);
        const bool active = ed.tab == tab;
        fill_round(dc, r, s(6), active ? kAccent : kCard, active ? kAccent : kBorder);
        text(dc, tab == 0 ? L"CPU 风扇" : L"GPU 风扇", r, ed.font_body,
             active ? RGB(255, 255, 255) : kText,
             DT_CENTER | DT_SINGLELINE | DT_VCENTER | DT_NOPREFIX);
    }

    draw_graph(dc, ed);
    draw_table(dc, ed);
    draw_force_row(dc, ed);
    draw_preview(dc, ed);
}

void begin_drag(Editor& ed, int x, int y) {
    const int idx = point_at(ed, x, y);
    if (idx < 0)
        return;
    ed.drag = idx;
    ed.mouse = {x, y};
    ::SetCapture(ed.hwnd);
    ::InvalidateRect(ed.hwnd, nullptr, FALSE);
}

void move_drag(Editor& ed, int x, int y) {
    ed.mouse = {x, y};
    if (ed.drag < 0)
        return;
    auto& pts = current_curve(ed).points;
    if (ed.drag >= static_cast<int>(pts.size()))
        return;
    auto& p = pts[ed.drag];

    int temp = std::clamp(x_to_temp(ed.graph, x), kTempMin, kTempMax);
    const int lo = ed.drag > 0 ? pts[ed.drag - 1].first + 1 : kTempMin;
    const int hi =
        ed.drag + 1 < static_cast<int>(pts.size()) ? pts[ed.drag + 1].first - 1 : kTempMax;
    temp = std::clamp(temp, lo, hi);
    p.first = temp;
    p.second = std::clamp(y_to_speed(ed.graph, y), 0, 100);
    ::InvalidateRect(ed.hwnd, nullptr, FALSE);
}

void end_drag(Editor& ed) {
    if (ed.drag < 0)
        return;
    ed.drag = -1;
    ::ReleaseCapture();
    refresh_table(ed);
    ::InvalidateRect(ed.hwnd, nullptr, FALSE);
}

void add_point(Editor& ed, int x, int y) {
    const int temp = std::clamp(x_to_temp(ed.graph, x), kTempMin, kTempMax);
    const int speed = std::clamp(y_to_speed(ed.graph, y), 0, 100);
    FanCurve& curve = current_curve(ed);
    for (const auto& p : curve.points) {
        if (p.first == temp)
            return; // one point per temperature keeps the table strictly ascending
    }
    // Reserve slots for fixed table temperatures that are still missing from
    // the curve: save() will insert them, so graph editing must not fill the
    // last 32-point slots and make the save fail validation.
    if (!set_curve_point_checked(curve, temp, speed)) {
        ::MessageBoxW(ed.hwnd,
                      L"曲线节点已达上限（最多 32 个点，其中为 45–90 °C 的 10 个表格固定温度预留了位置）。\n"
                      L"请先在图上右键删除一个节点，再添加新节点。",
                      kTitle, MB_ICONWARNING | MB_OK);
        return;
    }
    refresh_table(ed);
    ::InvalidateRect(ed.hwnd, nullptr, FALSE);
}

void remove_point(Editor& ed, int x, int y) {
    const int idx = point_at(ed, x, y);
    auto& pts = current_curve(ed).points;
    if (idx < 0 || pts.size() <= 2)
        return;
    pts.erase(pts.begin() + idx);
    ed.hover = -1;
    refresh_table(ed);
    ::InvalidateRect(ed.hwnd, nullptr, FALSE);
}

bool save(Editor& ed) {
    // The table's fixed temperatures are persistent curve nodes: save applies
    // every cell, inserting missing table temperatures. Check the final synced
    // size first and explain the real cause instead of letting save_curves fail
    // validation and reporting it as a file-write error.
    const int cpu_needed = synced_curve_point_count(ed.curves.cpu);
    const int gpu_needed = synced_curve_point_count(ed.curves.gpu);
    if (cpu_needed > kMaxCurvePoints || gpu_needed > kMaxCurvePoints) {
        wchar_t msg[512]{};
        std::swprintf(msg, sizeof(msg) / sizeof(msg[0]),
                      L"曲线点数超过上限：保存时需要把 45–90 °C 的 10 个表格固定温度补充为曲线节点，"
                      L"补充后 CPU 需要 %d 个点、GPU 需要 %d 个点，最多 %d 个点。\n"
                      L"请先在图上右键删除至少 %d 个多余的节点，再保存。",
                      cpu_needed, gpu_needed, kMaxCurvePoints,
                      std::max(cpu_needed, gpu_needed) - kMaxCurvePoints);
        ::MessageBoxW(ed.hwnd, msg, kTitle, MB_ICONWARNING | MB_OK);
        return false;
    }
    if (!apply_all_cells(ed)) {
        ::MessageBoxW(ed.hwnd,
                      L"补充表格固定温度点时超过 32 点上限。\n请先在图上右键删除多余的节点，再保存。",
                      kTitle, MB_ICONWARNING | MB_OK);
        return false;
    }

    const int safety = get_edit_int(ed.edit_safety);
    if (safety < kSafetyMin || safety > kSafetyMax) {
        ::MessageBoxW(ed.hwnd, L"安全温度需要在 30-120 °C 之间。", kTitle, MB_ICONWARNING | MB_OK);
        return false;
    }
    current_curve(ed).safety_temp = safety;

    const int interval = get_edit_int(ed.edit_interval);
    if (interval < 1 || interval > 10) {
        ::MessageBoxW(ed.hwnd, L"更新间隔需要在 1-10 秒之间。", kTitle, MB_ICONWARNING | MB_OK);
        return false;
    }
    ed.curves.interval_sec = interval;

    const int transition = get_edit_int(ed.edit_transition);
    if (transition < 0 || transition > 20) {
        ::MessageBoxW(ed.hwnd, L"过渡温度需要在 0-20 °C 之间。", kTitle, MB_ICONWARNING | MB_OK);
        return false;
    }
    ed.curves.transition_c = transition;
    const int up_confirm = get_edit_int(ed.edit_up_confirm);
    if (up_confirm < 0 || up_confirm > 60) {
        ::MessageBoxW(ed.hwnd, L"升温确认需要在 0-60 秒之间（0 = 关闭）。", kTitle,
                      MB_ICONWARNING | MB_OK);
        return false;
    }
    ed.curves.up_confirm_sec = up_confirm;
    const int up = get_edit_int(ed.edit_up);
    const int down = get_edit_int(ed.edit_down);
    if (up < 1 || up > 100 || down < 1 || down > 100) {
        ::MessageBoxW(ed.hwnd, L"升速/降速需要在 1-100 %/秒 之间。", kTitle,
                      MB_ICONWARNING | MB_OK);
        return false;
    }
    ed.curves.up_rate = up;
    ed.curves.down_rate = down;
    ed.curves.rate_limit = ::SendMessageW(ed.chk_rate, BM_GETCHECK, 0, 0) == BST_CHECKED;
    ed.curves.show_rpm = ::SendMessageW(ed.chk_rpm, BM_GETCHECK, 0, 0) == BST_CHECKED;
    ed.curves.show_power = ::SendMessageW(ed.chk_power, BM_GETCHECK, 0, 0) == BST_CHECKED;
    ed.curves.show_pch = ::SendMessageW(ed.chk_pch, BM_GETCHECK, 0, 0) == BST_CHECKED;
    ed.curves.show_disk = ::SendMessageW(ed.chk_disk, BM_GETCHECK, 0, 0) == BST_CHECKED;
    ed.curves.fan_assist.enabled =
        ::SendMessageW(ed.chk_assist, BM_GETCHECK, 0, 0) == BST_CHECKED;
    ed.curves.force_cooling.enabled =
        ::SendMessageW(ed.chk_force, BM_GETCHECK, 0, 0) == BST_CHECKED;
    ed.curves.fan_assist.cpu_to_gpu =
        ::SendMessageW(ed.chk_assist_cpu_gpu, BM_GETCHECK, 0, 0) == BST_CHECKED;
    ed.curves.fan_assist.gpu_to_cpu =
        ::SendMessageW(ed.chk_assist_gpu_cpu, BM_GETCHECK, 0, 0) == BST_CHECKED;
    for (const auto& spec : kPolicyEdits) {
        set_policy_value(ed.curves, spec,
                         get_edit_int(ed.policy_edits[static_cast<int>(spec.field)]));
    }
    if (!valid_fan_assist(ed.curves.fan_assist)) {
        ::MessageBoxW(ed.hwnd,
                      L"风扇联动辅助参数无效。\n"
                      L"温度需在 0-120°C、目标 1-100%；二档/三档目标须不低于两个触发目标且依次递增；\n"
                      L"补偿 0-50%，延迟 0-600000 ms，回差 0-30。",
                      kTitle, MB_ICONWARNING | MB_OK);
        return false;
    }
    if (!valid_force_cooling(ed.curves.force_cooling)) {
        ::MessageBoxW(ed.hwnd,
                      L"强制冷却目标温度需要在 0-150°C 之间。",
                      kTitle, MB_ICONWARNING | MB_OK);
        return false;
    }
    const int pch_s = get_edit_int(ed.edit_pch);
    const int disk_s = get_edit_int(ed.edit_disk);
    if (pch_s < 1 || pch_s > 60 || disk_s < 1 || disk_s > 60) {
        ::MessageBoxW(ed.hwnd, L"PCH / 硬盘刷新间隔需要在 1-60 秒之间。", kTitle,
                      MB_ICONWARNING | MB_OK);
        return false;
    }
    ed.curves.pch_refresh_ms = pch_s * 1000;
    ed.curves.disk_refresh_ms = disk_s * 1000;

    if (!validate_curves(ed.curves)) {
        ::MessageBoxW(ed.hwnd,
                      L"曲线设置未通过校验，未写入文件。\n"
                      L"请检查：每条曲线 2–32 个节点、温度 0–120 °C、转速 0–100%、"
                      L"安全温度 30–120 °C 及其他参数范围。",
                      kTitle, MB_ICONWARNING | MB_OK);
        return false;
    }
    if (!save_curves(to_utf8(ed.path), ed.curves)) {
        ::MessageBoxW(ed.hwnd, L"无法写入曲线文件，请检查目录是否可写。", kTitle,
                      MB_ICONERROR | MB_OK);
        return false;
    }
    ed.saved = true;
    return true;
}

void sync_edits(Editor& ed) {
    update_safety_edit(ed);
    set_edit_int(ed.edit_interval, ed.curves.interval_sec);
    set_edit_int(ed.edit_transition, ed.curves.transition_c);
    set_edit_int(ed.edit_up_confirm, ed.curves.up_confirm_sec);
    set_edit_int(ed.edit_up, ed.curves.up_rate);
    set_edit_int(ed.edit_down, ed.curves.down_rate);
    ::SendMessageW(ed.chk_rpm, BM_SETCHECK, ed.curves.show_rpm ? BST_CHECKED : BST_UNCHECKED, 0);
    ::SendMessageW(ed.chk_power, BM_SETCHECK,
                   ed.curves.show_power ? BST_CHECKED : BST_UNCHECKED, 0);
    ::SendMessageW(ed.chk_rate, BM_SETCHECK, ed.curves.rate_limit ? BST_CHECKED : BST_UNCHECKED,
                   0);
    ::SendMessageW(ed.chk_pch, BM_SETCHECK, ed.curves.show_pch ? BST_CHECKED : BST_UNCHECKED, 0);
    ::SendMessageW(ed.chk_disk, BM_SETCHECK, ed.curves.show_disk ? BST_CHECKED : BST_UNCHECKED, 0);
    ::SendMessageW(ed.chk_assist, BM_SETCHECK,
                   ed.curves.fan_assist.enabled ? BST_CHECKED : BST_UNCHECKED, 0);
    ::SendMessageW(ed.chk_force, BM_SETCHECK,
                   ed.curves.force_cooling.enabled ? BST_CHECKED : BST_UNCHECKED, 0);
    ::SendMessageW(ed.chk_assist_cpu_gpu, BM_SETCHECK,
                   ed.curves.fan_assist.cpu_to_gpu ? BST_CHECKED : BST_UNCHECKED, 0);
    ::SendMessageW(ed.chk_assist_gpu_cpu, BM_SETCHECK,
                   ed.curves.fan_assist.gpu_to_cpu ? BST_CHECKED : BST_UNCHECKED, 0);
    for (const auto& spec : kPolicyEdits) {
        set_edit_int(ed.policy_edits[static_cast<int>(spec.field)],
                     policy_value(ed.curves, spec));
    }
    set_edit_int(ed.edit_pch, ed.curves.pch_refresh_ms / 1000);
    set_edit_int(ed.edit_disk, ed.curves.disk_refresh_ms / 1000);
    refresh_table(ed);
}

void apply_page(Editor& ed) {
    const bool curves = ed.page == 0;
    const auto show = [](HWND hwnd, bool visible) {
        if (hwnd)
            ::ShowWindow(hwnd, visible ? SW_SHOW : SW_HIDE);
    };
    for (HWND hwnd : {ed.edit_safety, ed.edit_interval, ed.edit_transition, ed.edit_up_confirm,
                      ed.edit_up, ed.edit_down, ed.chk_rpm, ed.chk_power, ed.chk_rate,
                      ed.chk_pch, ed.chk_disk, ed.edit_pch, ed.edit_disk, ed.static_pch_unit,
                      ed.static_disk_unit, ed.chk_force})
        show(hwnd, curves);
    for (int row = 0; row < kCurveTableRows; ++row) {
        show(ed.table_cpu[row], curves);
        show(ed.table_gpu[row], curves);
    }
    for (HWND hwnd : {ed.chk_assist, ed.chk_assist_cpu_gpu, ed.chk_assist_gpu_cpu})
        show(hwnd, !curves);
    for (const auto& spec : kPolicyEdits) {
        const bool on_page = spec.assist_member ? !curves : curves;
        show(ed.policy_edits[static_cast<int>(spec.field)], on_page);
    }
    ::InvalidateRect(ed.hwnd, nullptr, FALSE);
}

LRESULT CALLBACK proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    auto* ed = reinterpret_cast<Editor*>(::GetWindowLongPtrW(hwnd, GWLP_USERDATA));

    switch (msg) {
    case WM_CREATE: {
        auto* cs = reinterpret_cast<CREATESTRUCTW*>(lp);
        ed = static_cast<Editor*>(cs->lpCreateParams);
        ed->hwnd = hwnd;
        ::SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(ed));

        ed->font_title = make_font(20, FW_SEMIBOLD);
        ed->font_body = make_font(13, FW_NORMAL);
        ed->font_small = make_font(12, FW_NORMAL);

        auto mk_child = [&](const wchar_t* cls, const wchar_t* caption, DWORD style, int x, int y,
                            int w, int h, int id) {
            HWND c = ::CreateWindowExW(0, cls, caption, WS_CHILD | WS_VISIBLE | style, x, y, w, h,
                                       hwnd, reinterpret_cast<HMENU>(static_cast<INT_PTR>(id)),
                                       nullptr, nullptr);
            ::SendMessageW(c, WM_SETFONT, reinterpret_cast<WPARAM>(ed->font_body), TRUE);
            return c;
        };

        ed->edit_safety = mk_child(L"EDIT", L"90",
                                   WS_BORDER | ES_NUMBER | ES_CENTER | ES_AUTOHSCROLL, s(128),
                                   s(498), s(60), s(24), ID_SAFETY);
        ed->edit_interval =
            mk_child(L"EDIT", L"2", WS_BORDER | ES_NUMBER | ES_CENTER | ES_AUTOHSCROLL, s(334),
                     s(498), s(48), s(24), ID_INTERVAL);
        ed->edit_transition =
            mk_child(L"EDIT", L"2", WS_BORDER | ES_NUMBER | ES_CENTER | ES_AUTOHSCROLL, s(128),
                     s(532), s(60), s(24), ID_TRANSITION);
        ed->edit_up_confirm =
            mk_child(L"EDIT", L"6", WS_BORDER | ES_NUMBER | ES_CENTER | ES_AUTOHSCROLL, s(824),
                     s(532), s(48), s(24), ID_UP_CONFIRM);
        ed->edit_up =
            mk_child(L"EDIT", L"60", WS_BORDER | ES_NUMBER | ES_CENTER | ES_AUTOHSCROLL, s(298),
                     s(532), s(48), s(24), ID_UP);
        ed->edit_down =
            mk_child(L"EDIT", L"20", WS_BORDER | ES_NUMBER | ES_CENTER | ES_AUTOHSCROLL, s(468),
                     s(532), s(48), s(24), ID_DOWN);

        ed->chk_rate = mk_child(L"BUTTON", L"限制升降速", BS_AUTOCHECKBOX, s(600), s(532),
                                s(120), s(24), ID_RATE);
        ed->chk_rpm = mk_child(L"BUTTON", L"显示转速 (RPM)", BS_AUTOCHECKBOX, s(24), s(568),
                               s(140), s(24), ID_RPM);
        ed->chk_power = mk_child(L"BUTTON", L"显示功耗 (W)", BS_AUTOCHECKBOX, s(174), s(568),
                                 s(140), s(24), ID_POWER);

        ed->chk_pch = mk_child(L"BUTTON", L"显示 PCH 温度", BS_AUTOCHECKBOX, s(24), s(600),
                               s(140), s(24), ID_CHK_PCH);
        ed->edit_pch = mk_child(L"EDIT", L"2",
                                WS_BORDER | ES_NUMBER | ES_CENTER | ES_AUTOHSCROLL, s(170),
                                s(600), s(44), s(24), ID_EDIT_PCH);
        ed->static_pch_unit =
            mk_child(L"STATIC", L"秒", SS_LEFT, s(218), s(600), s(30), s(24), 0);
        ed->chk_disk = mk_child(L"BUTTON", L"显示 硬盘温度", BS_AUTOCHECKBOX, s(300), s(600),
                                s(150), s(24), ID_CHK_DISK);
        ed->edit_disk = mk_child(L"EDIT", L"5",
                                 WS_BORDER | ES_NUMBER | ES_CENTER | ES_AUTOHSCROLL, s(460),
                                 s(600), s(44), s(24), ID_EDIT_DISK);
        ed->static_disk_unit = mk_child(L"STATIC", L"秒（刷新间隔）", SS_LEFT, s(508), s(600),
                                       s(140), s(24), 0);

        ed->chk_force = mk_child(L"BUTTON", L"手动开启强制冷却（双风扇满速）", BS_AUTOCHECKBOX, s(24),
                                 s(632), s(244), s(24), ID_FORCE_COOLING);
        ed->chk_assist = mk_child(L"BUTTON", L"启用风扇联动辅助", BS_AUTOCHECKBOX, s(24), s(86),
                                  s(190), s(24), ID_FAN_ASSIST);
        ed->chk_assist_cpu_gpu = mk_child(L"BUTTON", L"CPU→GPU 方向", BS_AUTOCHECKBOX, s(230),
                                         s(86), s(140), s(24), ID_ASSIST_CPU_GPU);
        ed->chk_assist_gpu_cpu = mk_child(L"BUTTON", L"GPU→CPU 方向", BS_AUTOCHECKBOX, s(380),
                                         s(86), s(140), s(24), ID_ASSIST_GPU_CPU);
        for (const auto& spec : kPolicyEdits) {
            ed->policy_edits[static_cast<int>(spec.field)] = mk_child(
                L"EDIT", L"0", WS_BORDER | ES_NUMBER | ES_CENTER | ES_AUTOHSCROLL,
                s(spec.edit_x), s(spec.y), s(spec.edit_w), s(20), policy_id(spec.field));
        }

        for (int row = 0; row < kCurveTableRows; row++) {
            const int y = s(143 + row * 30);
            ed->table_cpu[row] =
                mk_child(L"EDIT", L"0", WS_BORDER | ES_NUMBER | ES_CENTER | ES_AUTOHSCROLL, s(800),
                         y, s(56), s(24), ID_TABLE_BASE + row * 2);
            ed->table_gpu[row] = mk_child(L"EDIT", L"0",
                                          WS_BORDER | ES_NUMBER | ES_CENTER | ES_AUTOHSCROLL,
                                          s(864), y, s(56), s(24), ID_TABLE_BASE + row * 2 + 1);
        }

        auto button = [&](int id, const wchar_t* label, int x, int w) {
            mk_child(L"BUTTON", label, WS_TABSTOP, s(x), s(672), s(w), s(32), id);
        };
        button(ID_SAVE, L"保存并应用", 24, 140);
        button(ID_DEFAULT, L"恢复默认", 176, 120);
        button(ID_CANCEL, L"取消", 856, 100);

        sync_edits(*ed);
        // Themed checkboxes paint an opaque white strip over the custom
        // background; the classic rendering honours WM_CTLCOLORBTN instead.
    for (HWND c : {ed->chk_rate, ed->chk_rpm, ed->chk_power, ed->chk_pch,
                   ed->chk_disk, ed->chk_assist, ed->chk_force, ed->chk_assist_cpu_gpu,
                   ed->chk_assist_gpu_cpu}) {
            if (c)
                ::SetWindowTheme(c, L"", L"");
        }
        apply_page(*ed);
        return 0;
    }

    case WM_ERASEBKGND:
        return 1;

    case WM_CTLCOLORSTATIC: {
        HDC dc = reinterpret_cast<HDC>(wp);
        ::SetBkColor(dc, kBg);
        ::SetTextColor(dc, kText);
        static HBRUSH brush = ::CreateSolidBrush(kBg);
        return reinterpret_cast<LRESULT>(brush);
    }

    case WM_CTLCOLORBTN: {
        // The checkbox controls otherwise paint an opaque white strip over the
        // painted background; blend them into the page colour instead.
        const int id = ::GetDlgCtrlID(reinterpret_cast<HWND>(lp));
    if (id == ID_RPM || id == ID_POWER || id == ID_RATE ||
            id == ID_CHK_PCH || id == ID_CHK_DISK || id == ID_FAN_ASSIST ||
            id == ID_FORCE_COOLING || id == ID_ASSIST_CPU_GPU ||
            id == ID_ASSIST_GPU_CPU) {
            HDC dc = reinterpret_cast<HDC>(wp);
            ::SetBkColor(dc, kBg);
            ::SetTextColor(dc, kText);
            static HBRUSH brush = ::CreateSolidBrush(kBg);
            return reinterpret_cast<LRESULT>(brush);
        }
        break;
    }

    case WM_PAINT: {
        if (!ed)
            break;
        PAINTSTRUCT ps{};
        HDC dc = ::BeginPaint(hwnd, &ps);
        RECT rc{};
        ::GetClientRect(hwnd, &rc);
        HDC mem = ::CreateCompatibleDC(dc);
        HBITMAP bmp = ::CreateCompatibleBitmap(dc, rc.right, rc.bottom);
        HGDIOBJ old = ::SelectObject(mem, bmp);
        paint(mem, *ed, rc);
        ::BitBlt(dc, 0, 0, rc.right, rc.bottom, mem, 0, 0, SRCCOPY);
        ::SelectObject(mem, old);
        ::DeleteObject(bmp);
        ::DeleteDC(mem);
        ::EndPaint(hwnd, &ps);
        return 0;
    }

    case WM_LBUTTONDOWN: {
        if (!ed)
            break;
        const int x = GET_X_LPARAM(lp), y = GET_Y_LPARAM(lp);
        for (int page = 0; page < 2; ++page) {
            const RECT r = page_tab_rect(page);
            if (::PtInRect(&r, {x, y})) {
                if (ed->page != page) {
                    if (ed->drag >= 0) {
                        ed->drag = -1;
                        ::ReleaseCapture();
                    }
                    ed->hover = -1;
                    ed->page = page;
                    apply_page(*ed);
                }
                return 0;
            }
        }
        if (ed->page != 0)
            return 0;
        for (int tab = 0; tab < 2; tab++) {
            const RECT r = tab_rect(tab);
            if (::PtInRect(&r, {x, y})) {
                if (ed->tab != tab) {
                    commit_safety_draft(*ed);
                    ed->tab = tab;
                    update_safety_edit(*ed);
                    ::InvalidateRect(hwnd, nullptr, FALSE);
                }
                return 0;
            }
        }
        if (in_graph_hit(*ed, x, y))
            begin_drag(*ed, x, y);
        return 0;
    }

    case WM_MOUSEMOVE:
        if (!ed)
            break;
        if (ed->page != 0)
            return 0;
        if (ed->drag >= 0) {
            move_drag(*ed, GET_X_LPARAM(lp), GET_Y_LPARAM(lp));
            return 0;
        } else {
            const int x = GET_X_LPARAM(lp), y = GET_Y_LPARAM(lp);
            const int idx =
                in_graph_hit(*ed, x, y) ? point_at(*ed, x, y) : -1;
            if (idx != ed->hover) {
                ed->hover = idx;
                ::InvalidateRect(hwnd, nullptr, FALSE);
            }
        }
        break;

    case WM_LBUTTONUP:
        if (ed)
            end_drag(*ed);
        return 0;

    case WM_LBUTTONDBLCLK:
        if (ed) {
            if (ed->page != 0)
                return 0;
            const int x = GET_X_LPARAM(lp), y = GET_Y_LPARAM(lp);
            if (in_graph_hit(*ed, x, y) && point_at(*ed, x, y) < 0) {
                end_drag(*ed);
                add_point(*ed, x, y);
            }
        }
        return 0;

    case WM_RBUTTONUP:
        if (ed) {
            if (ed->page != 0)
                return 0;
            const int x = GET_X_LPARAM(lp), y = GET_Y_LPARAM(lp);
            if (in_graph_hit(*ed, x, y))
                remove_point(*ed, x, y);
        }
        return 0;

    case WM_COMMAND: {
        if (!ed)
            break;
        const int id = LOWORD(wp);
        const int code = HIWORD(wp);

        if (id >= ID_TABLE_BASE && id < ID_TABLE_BASE + kCurveTableRows * 2 && code == EN_CHANGE) {
            // Typing in a cell updates the curve immediately, so the graph follows
            // the table without pressing save. Only a focused cell counts: EN_CHANGE
            // is also raised by the programmatic text updates in refresh_table and
            // by control creation, and applying those would zero the curve.
            HWND cell = ::GetDlgItem(ed->hwnd, id);
            if (!ed->updating_table && cell != nullptr && ::GetFocus() == cell)
                apply_cell(*ed, (id - ID_TABLE_BASE) / 2, (id - ID_TABLE_BASE) % 2 == 1, false);
            return 0;
        }
        if (id >= ID_TABLE_BASE && id < ID_TABLE_BASE + kCurveTableRows * 2 && code == EN_KILLFOCUS) {
            if (!ed->updating_table)
                apply_cell(*ed, (id - ID_TABLE_BASE) / 2, (id - ID_TABLE_BASE) % 2 == 1, true);
            return 0;
        }

        switch (id) {
        case ID_SAVE:
            if (save(*ed))
                ::DestroyWindow(hwnd);
            return 0;
        case ID_DEFAULT:
            ed->curves = default_curves();
            sync_edits(*ed);
            ::InvalidateRect(hwnd, nullptr, FALSE);
            return 0;
        case ID_CANCEL:
            ::DestroyWindow(hwnd);
            return 0;
    case ID_RPM:
        case ID_POWER:
        case ID_RATE:
        case ID_CHK_PCH:
        case ID_CHK_DISK:
        case ID_FAN_ASSIST:
        case ID_FORCE_COOLING:
        case ID_ASSIST_CPU_GPU:
        case ID_ASSIST_GPU_CPU:
            return 0; // read on save
        default:
            return 0;
        }
    }

    case WM_CLOSE:
        ::DestroyWindow(hwnd);
        return 0;

    default:
        break;
    }
    return ::DefWindowProcW(hwnd, msg, wp, lp);
}

} // namespace

bool show_curve_editor(HWND owner, HINSTANCE inst, const std::wstring& path) {
    // The editor is a fixed-size dense layout in DIPs. On small or scaled
    // laptop displays (1366x768, 150% DPI) 980x720 DIP can exceed the work
    // area and push the bottom Save/Cancel buttons off-screen, so shrink the
    // layout scale uniformly until the whole window fits the monitor's work
    // area. Non-client thickness is measured for this window style.
    MONITORINFO monitor_info{};
    monitor_info.cbSize = sizeof(monitor_info);
    if (!::GetMonitorInfoW(::MonitorFromWindow(owner, MONITOR_DEFAULTTONEAREST), &monitor_info)) {
        monitor_info.rcWork = {0, 0, ::GetSystemMetrics(SM_CXSCREEN),
                               ::GetSystemMetrics(SM_CYSCREEN)};
    }
    const int work_left = monitor_info.rcWork.left;
    const int work_top = monitor_info.rcWork.top;
    const int work_width = monitor_info.rcWork.right - work_left;
    const int work_height = monitor_info.rcWork.bottom - work_top;

    HDC screen = ::GetDC(nullptr);
    const float dpi_scale = ::GetDeviceCaps(screen, LOGPIXELSX) / 96.0f;
    ::ReleaseDC(nullptr, screen);
    const DWORD style = WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU;
    RECT probe_rc{0, 0, 100, 100};
    ::AdjustWindowRectEx(&probe_rc, style, FALSE, WS_EX_DLGMODALFRAME);
    const int nc_w = (probe_rc.right - probe_rc.left) - 100;
    const int nc_h = (probe_rc.bottom - probe_rc.top) - 100;
    g_scale = dpi_scale;
    if (work_width > nc_w)
        g_scale = std::min(g_scale, (work_width - nc_w) / 980.0f);
    if (work_height > nc_h)
        g_scale = std::min(g_scale, (work_height - nc_h) / 720.0f);
    g_scale = std::max(g_scale, 0.5f);

    Editor ed;
    ed.owner = owner;
    ed.path = path;
    if (auto loaded = load_curves(to_utf8(path)))
        ed.curves = std::move(*loaded);
    else
        ed.curves = default_curves();
    ed.graph = graph_rect();

    if (!g_class_registered) {
        WNDCLASSEXW wc{};
        wc.cbSize = sizeof(wc);
        wc.lpfnWndProc = proc;
        wc.hInstance = inst;
        wc.hCursor = ::LoadCursorW(nullptr, IDC_ARROW);
        wc.lpszClassName = kClass;
        wc.style = CS_DBLCLKS;
        ::RegisterClassExW(&wc);
        g_class_registered = true;
    }

    RECT rc{0, 0, s(980), s(720)};
    ::AdjustWindowRectEx(&rc, style, FALSE, WS_EX_DLGMODALFRAME);
    const int width = rc.right - rc.left;
    const int height = rc.bottom - rc.top;
    int x = work_left + (work_width - width) / 2;
    int y = work_top + (work_height - height) / 2;
    x = width <= work_width ? std::clamp(x, work_left, work_left + work_width - width) : work_left;
    y = height <= work_height ? std::clamp(y, work_top, work_top + work_height - height) : work_top;
    HWND hwnd = ::CreateWindowExW(WS_EX_CONTROLPARENT | WS_EX_DLGMODALFRAME, kClass, kTitle,
                                  style, x, y, width, height, owner, nullptr, inst, &ed);
    if (!hwnd)
        return false;

    ::EnableWindow(owner, FALSE);
    ::ShowWindow(hwnd, SW_SHOW);
    ::UpdateWindow(hwnd);

    MSG msg{};
    while (::IsWindow(hwnd) && ::GetMessageW(&msg, nullptr, 0, 0) > 0) {
        if (!::IsDialogMessageW(hwnd, &msg)) {
            ::TranslateMessage(&msg);
            ::DispatchMessageW(&msg);
        }
    }
    if (::IsWindow(hwnd))
        ::DestroyWindow(hwnd);

    ::EnableWindow(owner, TRUE);
    ::SetForegroundWindow(owner);
    return ed.saved;
}

} // namespace cfc
