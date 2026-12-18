// ============================================================================
//  host/system_bus 实现
//
//  阅读顺序：
//    Start → Poll（RefreshRemote/RefreshPower/RefreshFullscreen/RefreshTime
//    → UpdateConditions → EmitState）→ SetSessionLocked / OnDisplayChanged
//
//  大面积遮挡检测（RefreshFullscreen）：用 EnumWindows 遍历所有顶层应用窗口（不只看前台），
//  只要存在任意“最大化 / 覆盖整屏 / ≥85% 显示器面积”的可见应用窗口就暂停（IsCoveringAppWindow）。
// ============================================================================

#include "host/system_bus.h"

#include "common/log.h"

#include <windows.h>
#include <dwmapi.h>

#include <chrono>
#include <cmath>
#include <cstring>
#include <string>
#include <utility>

namespace lwp::host {
namespace {

// 排除的桌面/任务栏窗口类：这些不是“应用”，不能触发全屏暂停
bool IsShellWindowClass(const wchar_t* className)
{
    return wcscmp(className, L"Progman") == 0 || wcscmp(className, L"WorkerW") == 0 ||
           wcscmp(className, L"SHELLDLL_DefView") == 0 ||
           _wcsicmp(className, L"Shell_TrayWnd") == 0 ||
           _wcsicmp(className, L"Shell_SecondaryTrayWnd") == 0;
}

// 窗口是否被 DWM 披覆（其他虚拟桌面、挂起的 UWP 应用等不可见窗口）
bool IsWindowCloaked(HWND hwnd)
{
    DWORD cloaked = 0;
    if (SUCCEEDED(DwmGetWindowAttribute(hwnd, DWMWA_CLOAKED, &cloaked, sizeof(cloaked))))
    {
        return cloaked != 0;
    }
    return false;
}

// 判断一个顶层窗口是否属于“占据屏幕大部分区域的应用窗口”（最大化 / 覆盖整屏 / ≥85% 面积）。
// 调用方用 EnumWindows 遍历所有顶层窗口（不再只看前台窗口：大窗口被小窗口/任务栏菜单暂时
// 盖住时桌面壁纸仍然不可见，不能因为前台变成了小窗口就恢复播放）。
bool IsCoveringAppWindow(HWND hwnd)
{
    if (!hwnd || !IsWindowVisible(hwnd) || IsIconic(hwnd))
    {
        return false;
    }
    DWORD processId = 0;
    GetWindowThreadProcessId(hwnd, &processId);
    if (processId == GetCurrentProcessId())
    {
        return false;  // 我们自己的控制/宿主窗口
    }
    wchar_t className[64] = {};
    if (GetClassNameW(hwnd, className, 64) == 0)
    {
        return false;
    }
    if (IsShellWindowClass(className))
    {
        return false;  // 桌面/任务栏等 Shell 窗口
    }
    const LONG_PTR exStyle = GetWindowLongPtrW(hwnd, GWL_EXSTYLE);
    // 忽略浮层：工具窗口/分层/不激活/鼠标穿透窗口（NVIDIA Overlay、WebView2 组合托管窗口、
    // 输入法候选框、提示窗口、桌面小组件等都不是“挡住壁纸的应用窗口”）
    const LONG_PTR kOverlayStyle = WS_EX_TOOLWINDOW | WS_EX_LAYERED | WS_EX_NOACTIVATE |
                                   WS_EX_TRANSPARENT;
    if ((exStyle & kOverlayStyle) != 0)
    {
        return false;
    }
    // 1) 最大化窗口（覆盖工作区，任务栏可见）
    if (IsZoomed(hwnd))
    {
        return !IsWindowCloaked(hwnd);
    }
    const HMONITOR monitor = MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST);
    if (!monitor)
    {
        return false;
    }
    MONITORINFO info = {};
    info.cbSize = sizeof(info);
    RECT windowRect = {};
    if (!GetMonitorInfoW(monitor, &info) || !GetWindowRect(hwnd, &windowRect))
    {
        return false;
    }
    const RECT& monitorRect = info.rcMonitor;
    // 2) 窗口矩形覆盖整块显示器（允许 1 像素误差）：全屏视频/独占或边框全屏游戏/无边框全屏应用
    constexpr LONG kTolerance = 1;
    const bool coversMonitor = windowRect.left <= monitorRect.left + kTolerance &&
                               windowRect.top <= monitorRect.top + kTolerance &&
                               windowRect.right >= monitorRect.right - kTolerance &&
                               windowRect.bottom >= monitorRect.bottom - kTolerance;
    if (!coversMonitor)
    {
        // 3) 窗口与显示器交集面积 ≥ 显示器面积 85%：手动拉大的大窗口/无最大化标志的类全屏窗口
        RECT intersection = {};
        if (!IntersectRect(&intersection, &windowRect, &monitorRect))
        {
            return false;
        }
        const long long monitorArea =
            static_cast<long long>(monitorRect.right - monitorRect.left) *
            static_cast<long long>(monitorRect.bottom - monitorRect.top);
        const long long coveredArea =
            static_cast<long long>(intersection.right - intersection.left) *
            static_cast<long long>(intersection.bottom - intersection.top);
        constexpr long long kCoverPercent = 85;
        if (monitorArea <= 0 || coveredArea * 100 < monitorArea * kCoverPercent)
        {
            return false;
        }
    }
    return !IsWindowCloaked(hwnd);
}

}  // namespace

SystemBus::SystemBus() = default;

SystemBus::~SystemBus()
{
    Stop();
}

void SystemBus::Start(ConditionCallback onCondition, StateCallback onState)
{
    onCondition_ = std::move(onCondition);
    onState_ = std::move(onState);
    started_ = true;
    hasEmitted_ = false;

    // 测试开关：LWP_TEST_ON_BATTERY=1 模拟电池供电（仅验证暂停原因聚合用）
    wchar_t value[16] = {};
    const DWORD length = GetEnvironmentVariableW(L"LWP_TEST_ON_BATTERY", value, 16);
    debugForceBattery_ = (length > 0 && length < 16 && value[0] == L'1');

    // 初始化条件缓存（Start 前全部为 false；初始真正成立的条件会在 Poll 里触发回调）
    prevFullscreen_ = false;
    prevBattery_ = false;
    prevLocked_ = false;
    prevRemote_ = false;
    state_ = core::SystemState{};
    state_.onAcPower = true;

    RefreshDisplay();
    // 立即采集一次：条件成立会触发 onCondition，并推送首帧状态快照
    Poll();
}

void SystemBus::Stop()
{
    started_ = false;
    hasEmitted_ = false;
    onCondition_ = nullptr;
    onState_ = nullptr;
    prevFullscreen_ = false;
    prevBattery_ = false;
    prevLocked_ = false;
    prevRemote_ = false;
}

void SystemBus::Poll()
{
    if (!started_)
    {
        return;
    }
    bool dirty = false;
    dirty |= RefreshRemote();
    dirty |= RefreshPower();
    dirty |= RefreshFullscreen();
    dirty |= RefreshTime();
    UpdateConditions();
    if (dirty || !hasEmitted_)
    {
        hasEmitted_ = true;
        EmitState();
    }
}

void SystemBus::UpdateConditions()
{
    auto update = [this](core::PauseReason reason, bool& previous, bool current) {
        if (previous == current)
        {
            return;
        }
        previous = current;
        if (onCondition_)
        {
            onCondition_(reason, current);
        }
    };
    update(core::PauseReason::Fullscreen, prevFullscreen_, state_.fullscreenAppActive);
    update(core::PauseReason::Battery, prevBattery_, !state_.onAcPower);
    update(core::PauseReason::RemoteSession, prevRemote_, state_.remoteSession);
    update(core::PauseReason::Locked, prevLocked_, state_.sessionLocked);
}

void SystemBus::EmitState()
{
    if (onState_)
    {
        onState_(state_);
    }
}

void SystemBus::SetSessionLocked(bool locked)
{
    if (!started_)
    {
        return;
    }
    if (state_.sessionLocked == locked)
    {
        return;
    }
    state_.sessionLocked = locked;
    UpdateConditions();
    hasEmitted_ = true;
    EmitState();
}

void SystemBus::OnDisplayChanged()
{
    if (!started_)
    {
        return;
    }
    RefreshDisplay();
    RefreshTime();
    hasEmitted_ = true;
    EmitState();
}

bool SystemBus::RefreshRemote()
{
    const bool remote = GetSystemMetrics(SM_REMOTESESSION) != 0;
    if (state_.remoteSession == remote)
    {
        return false;
    }
    state_.remoteSession = remote;
    return true;
}

bool SystemBus::RefreshPower()
{
    bool onAc = true;
    bool hasBattery = false;
    int percent = -1;
    bool charging = false;

    if (debugForceBattery_)
    {
        // 测试开关：模拟未接电源（电池 50%）
        onAc = false;
        hasBattery = true;
        percent = 50;
        charging = false;
    }
    else
    {
        SYSTEM_POWER_STATUS status = {};
        if (GetSystemPowerStatus(&status))
        {
            // ACLineStatus：0=离线（电池供电），1=在线，255=未知（按在线处理）
            onAc = status.ACLineStatus != 0;
            // BatteryFlag 0x80 = 无系统电池；0xFF = 未知
            hasBattery = (status.BatteryFlag & 0x80) == 0 && status.BatteryFlag != 0xFF;
            percent = (status.BatteryLifePercent <= 100)
                          ? static_cast<int>(status.BatteryLifePercent)
                          : -1;
            charging = (status.BatteryFlag & 0x08) != 0;
        }
    }

    bool changed = false;
    if (state_.onAcPower != onAc) { state_.onAcPower = onAc; changed = true; }
    if (state_.hasBattery != hasBattery) { state_.hasBattery = hasBattery; changed = true; }
    if (state_.batteryPercent != percent) { state_.batteryPercent = percent; changed = true; }
    if (state_.charging != charging) { state_.charging = charging; changed = true; }
    return changed;
}

bool SystemBus::RefreshFullscreen()
{
    // 遍历所有顶层窗口：只要存在任意“最大化/覆盖整屏/≥85% 面积”的应用窗口就暂停，
    // 不要求它是前台窗口（后台大窗口被小窗口/菜单/任务栏暂时盖住时壁纸仍不可见）
    bool active = false;
    EnumWindows(
        [](HWND hwnd, LPARAM lParam) -> BOOL {
            if (IsCoveringAppWindow(hwnd))
            {
                *reinterpret_cast<bool*>(lParam) = true;
                return FALSE;  // 找到即停
            }
            return TRUE;
        },
        reinterpret_cast<LPARAM>(&active));
    if (state_.fullscreenAppActive == active)
    {
        return false;
    }
    state_.fullscreenAppActive = active;
    return true;
}

bool SystemBus::RefreshTime()
{
    SYSTEMTIME st = {};
    GetLocalTime(&st);
    const bool secondChanged = state_.year != st.wYear || state_.month != st.wMonth ||
                               state_.day != st.wDay || state_.hour != st.wHour ||
                               state_.minute != st.wMinute || state_.second != st.wSecond ||
                               state_.weekday != st.wDayOfWeek;
    state_.year = st.wYear;
    state_.month = st.wMonth;
    state_.day = st.wDay;
    state_.hour = st.wHour;
    state_.minute = st.wMinute;
    state_.second = st.wSecond;
    state_.weekday = st.wDayOfWeek;

    const auto now = std::chrono::system_clock::now();
    state_.unixMs = std::chrono::duration_cast<std::chrono::milliseconds>(
                        now.time_since_epoch())
                        .count();

    // UTC 偏移：GetTimeZoneInformation 的 Bias 是“本地时间 → UTC”需要加的分钟数，取反即 UTC 偏移
    TIME_ZONE_INFORMATION tz = {};
    const DWORD tzId = GetTimeZoneInformation(&tz);
    LONG bias = tz.Bias;
    if (tzId == TIME_ZONE_ID_DAYLIGHT)
    {
        bias += tz.DaylightBias;
    }
    else if (tzId == TIME_ZONE_ID_STANDARD)
    {
        bias += tz.StandardBias;
    }
    state_.utcOffsetMinutes = -static_cast<int>(bias);
    return secondChanged;
}

bool SystemBus::RefreshDisplay()
{
    const int count = GetSystemMetrics(SM_CMONITORS);
    int width = GetSystemMetrics(SM_CXSCREEN);
    int height = GetSystemMetrics(SM_CYSCREEN);

    POINT origin = { 0, 0 };
    const HMONITOR primary = MonitorFromPoint(origin, MONITOR_DEFAULTTOPRIMARY);
    MONITORINFO info = {};
    info.cbSize = sizeof(info);
    if (primary && GetMonitorInfoW(primary, &info))
    {
        width = info.rcMonitor.right - info.rcMonitor.left;
        height = info.rcMonitor.bottom - info.rcMonitor.top;
    }

    int dpi = 96;
    const UINT systemDpi = GetDpiForSystem();
    if (systemDpi > 0)
    {
        dpi = static_cast<int>(systemDpi);
    }
    const double scale = static_cast<double>(dpi) / 96.0;

    bool changed = false;
    if (state_.monitorCount != count) { state_.monitorCount = count; changed = true; }
    if (state_.primaryWidth != width) { state_.primaryWidth = width; changed = true; }
    if (state_.primaryHeight != height) { state_.primaryHeight = height; changed = true; }
    if (state_.dpi != dpi) { state_.dpi = dpi; changed = true; }
    if (std::fabs(state_.scale - scale) > 1e-9) { state_.scale = scale; changed = true; }
    return changed;
}

}  // namespace lwp::host
