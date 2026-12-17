// ============================================================================
//  host/input_router 实现
//
//  阅读顺序建议：
//    Start → OnRawInput → HandleRawMouse → FlushPendingMove / HandleButtonWheel
//    → SendMouseMove / SendEvent → LeaveIfInside；Tick 做限速冲刷与暂停补发 LEAVE
//
//  几个关键细节：
//    - RawInput 给的是“相对位移 + 按键标志”，不直接给屏幕坐标；每个 WM_INPUT
//      都用 GetCursorPos 取当前光标位置（物理像素），配合显示器矩形换算局部坐标。
//    - 鼠标移动限速 16ms：RawInput 包只更新 pending；真正发送前才做跨进程
//      图标命中测试（避免 1000Hz 鼠标每次都发 SendMessageTimeout 拖慢系统）。
//    - 桌面图标命中测试用跨进程 LVM_HITTEST：LVHITTESTINFO 必须分配在资源管理器
//      进程里（VirtualAllocEx + WriteProcessMemory），再 SendMessageTimeout；否则
//      explorer 访问不属于它的指针会失败甚至崩溃。失败/超时策略见函数注释。
// ============================================================================

#include "host/input_router.h"

#include "common/log.h"

#include <commctrl.h>  // LVM_HITTEST / LVHITTESTINFO

#include <algorithm>
#include <cstddef>  // offsetof

#include <cstring>
#include <string>

namespace lwp::host {
namespace {

constexpr ULONGLONG kMoveIntervalMs = 16;  // 移动转发最小间隔（约 60Hz）

// RawInput 中我们关心的鼠标按钮/滚轮标志
constexpr WORD kButtonWheelMask =
    RI_MOUSE_LEFT_BUTTON_DOWN | RI_MOUSE_LEFT_BUTTON_UP | RI_MOUSE_RIGHT_BUTTON_DOWN |
    RI_MOUSE_RIGHT_BUTTON_UP | RI_MOUSE_MIDDLE_BUTTON_DOWN | RI_MOUSE_MIDDLE_BUTTON_UP |
    RI_MOUSE_WHEEL;

// 跨进程 LVM_HITTEST 的远程结构：不同 SDK 版本的 LVHITTESTINFO 尾部带扩展字段，
// 但前三个字段固定为 POINT pt(0..7) / UINT flags(8..11) / int iItem(12..15)。
static_assert(offsetof(LVHITTESTINFO, iItem) == 12, "LVHITTESTINFO 布局与预期不符");

// 经典结构回退查找：顶层窗口 → SHELLDLL_DefView → SysListView32
struct DefViewSearch
{
    HWND listView = nullptr;
};

BOOL CALLBACK EnumFindDesktopListProc(HWND top, LPARAM lp)
{
    HWND defView = FindWindowExW(top, nullptr, L"SHELLDLL_DefView", nullptr);
    if (defView)
    {
        HWND listView = FindWindowExW(defView, nullptr, L"SysListView32", nullptr);
        if (listView)
        {
            reinterpret_cast<DefViewSearch*>(lp)->listView = listView;
            return FALSE;  // 找到即停
        }
    }
    return TRUE;
}

const char* EventTypeName(players::InputEvent::Type type)
{
    using Type = players::InputEvent::Type;
    switch (type)
    {
    case Type::MouseMove: return "move";
    case Type::MouseDown: return "down";
    case Type::MouseUp: return "up";
    case Type::Wheel: return "wheel";
    case Type::KeyDown: return "keydown";
    case Type::KeyUp: return "keyup";
    case Type::Leave: return "leave";
    }
    return "unknown";
}

}  // namespace

InputRouter::InputRouter() = default;

InputRouter::~InputRouter()
{
    Stop();
}

bool InputRouter::Start(HWND notifyWindow)
{
    if (started_)
    {
        return true;  // 幂等
    }
    if (!notifyWindow || !IsWindow(notifyWindow))
    {
        log::Warn("InputRouter：无效的通知窗口，跳过 RawInput 注册");
        return false;
    }

    // 读取临时配置/调试开关（后续设置界面接管后移除环境变量）
    wchar_t value[32] = {};
    DWORD len = GetEnvironmentVariableW(L"LWP_INPUT_OVER_ICONS", value, 32);
    forwardOverIcons_ = (len > 0 && len < 32 && value[0] == L'1');
    len = GetEnvironmentVariableW(L"LWP_INPUT_LOG", value, 32);
    verboseLog_ = (len > 0 && len < 32 && value[0] == L'1');

    RAWINPUTDEVICE device = {};
    device.usUsagePage = 0x01;        // Generic Desktop Controls
    device.usUsage = 0x02;            // Mouse
    device.dwFlags = RIDEV_INPUTSINK; // 后台接收（不需要焦点/前台窗口）
    device.hwndTarget = notifyWindow;
    if (!RegisterRawInputDevices(&device, 1, sizeof(device)))
    {
        log::Error("InputRouter：注册 RawInput 鼠标设备失败：GetLastError={}", GetLastError());
        return false;
    }

    notifyWindow_ = notifyWindow;
    started_ = true;
    log::Info("InputRouter：RawInput 鼠标已注册（hwnd=0x{:X}，图标上转发={}，详细日志={}）",
              reinterpret_cast<uintptr_t>(notifyWindow), forwardOverIcons_, verboseLog_);
    // 如果键盘权限在 Start 之前已经开启，这里补注册键盘设备
    UpdateKeyboardDeviceRegistration();
    return true;
}

void InputRouter::Stop()
{
    if (started_ && notifyWindow_)
    {
        // RIDEV_REMOVE + hwndTarget=NULL 注销之前注册的设备（尽力而为）
        RAWINPUTDEVICE devices[2] = {};
        devices[0].usUsagePage = 0x01;
        devices[0].usUsage = 0x02;  // Mouse
        devices[0].dwFlags = RIDEV_REMOVE;
        devices[0].hwndTarget = nullptr;
        devices[1].usUsagePage = 0x01;
        devices[1].usUsage = 0x06;  // Keyboard
        devices[1].dwFlags = RIDEV_REMOVE;
        devices[1].hwndTarget = nullptr;
        RegisterRawInputDevices(devices, keyboardDeviceRegistered_ ? 2 : 1, sizeof(RAWINPUTDEVICE));
        log::Info("InputRouter：RawInput 设备已注销");
    }
    started_ = false;
    notifyWindow_ = nullptr;
    keyboardEnabled_ = false;
    keyboardDeviceRegistered_ = false;
    pendingMove_ = false;
    insideDisplay_ = -1;
    leftDown_ = rightDown_ = middleDown_ = false;
    shiftDown_ = ctrlDown_ = altDown_ = winDown_ = false;
    heldKeys_.clear();
    suppressedKeys_.clear();
    ReleaseIconHitTest();
}

void InputRouter::SetMonitors(const std::vector<RECT>& monitors)
{
    monitors_ = monitors;
    pendingMove_ = false;
}

void InputRouter::SetPlayer(players::Player* player)
{
    if (player_ != player)
    {
        if (insideDisplay_ >= 0)
        {
            // 播放器切换/释放前先让旧页面收到 LEAVE（此时 player_ 仍指向旧播放器）
            LeaveIfInside("播放器切换");
        }
        if (!heldKeys_.empty())
        {
            ReleaseHeldKeys("播放器切换");
        }
    }
    player_ = player;
    if (!player_)
    {
        pendingMove_ = false;
    }
}

void InputRouter::Reset()
{
    // 宿主重建/播放器切换时调用：页面马上会被卸载，不发送 LEAVE/KeyUp，只清本地状态
    pendingMove_ = false;
    insideDisplay_ = -1;
    leftDown_ = rightDown_ = middleDown_ = false;
    monitors_.clear();
    // 键盘：清空按下记录与修饰键状态（RawInput 设备保持注册，重建后继续工作）
    heldKeys_.clear();
    suppressedKeys_.clear();
    shiftDown_ = ctrlDown_ = altDown_ = winDown_ = false;
    ReleaseIconHitTest();
}

void InputRouter::SetKeyboardEnabled(bool enabled)
{
    if (keyboardEnabled_ == enabled)
    {
        return;
    }
    if (!enabled)
    {
        ReleaseHeldKeys("键盘权限已关闭");
        keyboardEnabled_ = false;
        UpdateKeyboardDeviceRegistration();
        log::Info("InputRouter：键盘输入已关闭（未授予 keyboard 权限，默认拒绝）");
        return;
    }
    keyboardEnabled_ = true;
    UpdateKeyboardDeviceRegistration();
    if (keyboardEnabled_)
    {
        log::Info("InputRouter：键盘输入已启用（授权来源：wallpaper.json permissions 含 keyboard）；"
                  "仅桌面激活时转发，不记录按键内容");
    }
}

void InputRouter::UpdateKeyboardDeviceRegistration()
{
    if (!started_ || !notifyWindow_)
    {
        return;
    }
    RAWINPUTDEVICE device = {};
    device.usUsagePage = 0x01;
    device.usUsage = 0x06;  // Keyboard
    if (keyboardEnabled_)
    {
        if (keyboardDeviceRegistered_)
        {
            return;
        }
        device.dwFlags = RIDEV_INPUTSINK;  // 被动接收，不拦截/不消耗按键
        device.hwndTarget = notifyWindow_;
        if (RegisterRawInputDevices(&device, 1, sizeof(device)))
        {
            keyboardDeviceRegistered_ = true;
        }
        else
        {
            log::Warn("InputRouter：注册 RawInput 键盘设备失败：GetLastError={}（键盘交互不可用）",
                      GetLastError());
            keyboardEnabled_ = false;
        }
        return;
    }
    if (!keyboardDeviceRegistered_)
    {
        return;
    }
    device.dwFlags = RIDEV_REMOVE;
    device.hwndTarget = nullptr;
    RegisterRawInputDevices(&device, 1, sizeof(device));
    keyboardDeviceRegistered_ = false;
}

void InputRouter::OnRawInput(HRAWINPUT rawInput)
{
    if (!started_ || !rawInput)
    {
        return;
    }
    UINT size = 0;
    if (GetRawInputData(rawInput, RID_INPUT, nullptr, &size, sizeof(RAWINPUTHEADER)) != 0 ||
        size == 0)
    {
        return;
    }
    if (size > sizeof(RAWINPUT))
    {
        return;  // 非鼠标或异常数据；我们只注册了鼠标
    }
    RAWINPUT raw = {};
    if (GetRawInputData(rawInput, RID_INPUT, &raw, &size, sizeof(RAWINPUTHEADER)) != size)
    {
        return;
    }
    if (raw.header.dwType == RIM_TYPEMOUSE)
    {
        HandleRawMouse(raw.data.mouse);
    }
    else if (raw.header.dwType == RIM_TYPEKEYBOARD)
    {
        HandleRawKeyboard(raw.data.keyboard);
    }
}

void InputRouter::HandleRawMouse(const RAWMOUSE& mouse)
{
    if (!started_)
    {
        return;
    }
    POINT screenPoint = {};
    if (!GetCursorPos(&screenPoint))
    {
        return;
    }

    const WORD flags = mouse.usButtonFlags;
    const bool hasButtonOrWheel = (flags & kButtonWheelMask) != 0;
    // RawInput 的相对位移通常放在 lLastX/lLastY；绝对设备带 MOUSE_MOVE_ABSOLUTE
    const bool moved = mouse.lLastX != 0 || mouse.lLastY != 0 ||
                       (mouse.usFlags & MOUSE_MOVE_ABSOLUTE) != 0;

    int displayIndex = -1;
    std::string_view reason;
    if (!CheckBasicForwardable(screenPoint, displayIndex, reason))
    {
        // 不可转发：仍需同步真实按键状态，避免恢复后页面收到错误的按键掩码
        UpdateButtonStatesOnly(flags);
        pendingMove_ = false;
        LeaveIfInside(reason);
        return;
    }

    // 纯移动不在这里立即发送：WM_INPUT 到达瞬间 GetCursorPos 可能还没反映本次移动
    // （实测合成绝对移动的首包会拿到上一个光标位置），所以只置 pending，
    // 由 Tick 在下一拍（≥16ms 后）重新取最新光标位置再转发，同时天然实现移动限速。
    if (moved)
    {
        pendingMove_ = true;
    }

    if (hasButtonOrWheel)
    {
        // 按键/滚轮不节流：先强制转发当前位置移动（保证页面坐标顺序），再发按键/滚轮
        if (pendingMove_)
        {
            pendingMove_ = false;
            lastFlushTick_ = GetTickCount64();
            FlushMoveAt(screenPoint);
        }
        HandleButtonWheel(screenPoint, mouse);
    }
}

void InputRouter::FlushMoveAt(POINT screenPoint)
{
    int displayIndex = -1;
    std::string_view reason;
    if (!CheckBasicForwardable(screenPoint, displayIndex, reason))
    {
        LeaveIfInside(reason);
        return;
    }
    if (!forwardOverIcons_ && IsOverDesktopIcon(screenPoint))
    {
        LeaveIfInside("桌面图标区域");
        return;
    }
    SendMouseMove(screenPoint, displayIndex);
}

void InputRouter::HandleButtonWheel(POINT screenPoint, const RAWMOUSE& mouse)
{
    const WORD flags = mouse.usButtonFlags;
    int displayIndex = -1;
    std::string_view reason;
    if (!CheckBasicForwardable(screenPoint, displayIndex, reason))
    {
        UpdateButtonStatesOnly(flags);
        LeaveIfInside(reason);
        return;
    }
    if (!forwardOverIcons_ && IsOverDesktopIcon(screenPoint))
    {
        UpdateButtonStatesOnly(flags);
        LeaveIfInside("桌面图标区域");
        return;
    }

    if (insideDisplay_ != displayIndex)
    {
        if (insideDisplay_ >= 0)
        {
            LeaveIfInside("切换显示器");
        }
        insideDisplay_ = displayIndex;
        log::Info("InputRouter：开始向显示器 {} 转发鼠标输入", displayIndex);
    }

    // RawInput 的 usButtonData 是 unsigned short；滚轮增量按有符号 16 位解释
    const int wheelDelta = static_cast<short>(mouse.usButtonData);
    // 固定顺序：左、右、中按下/抬起，最后滚轮（同包可能同时带多个标志）
    // 注意 Down 事件前先置位、Up 事件前先清位，使 mouseButtons 反映事件发生后的状态
    if (flags & RI_MOUSE_LEFT_BUTTON_DOWN)
    {
        leftDown_ = true;
        SendEvent(displayIndex, players::InputEvent::Type::MouseDown, 0, 0, screenPoint);
    }
    if (flags & RI_MOUSE_LEFT_BUTTON_UP)
    {
        leftDown_ = false;
        SendEvent(displayIndex, players::InputEvent::Type::MouseUp, 0, 0, screenPoint);
    }
    if (flags & RI_MOUSE_RIGHT_BUTTON_DOWN)
    {
        rightDown_ = true;
        SendEvent(displayIndex, players::InputEvent::Type::MouseDown, 1, 0, screenPoint);
    }
    if (flags & RI_MOUSE_RIGHT_BUTTON_UP)
    {
        rightDown_ = false;
        SendEvent(displayIndex, players::InputEvent::Type::MouseUp, 1, 0, screenPoint);
    }
    if (flags & RI_MOUSE_MIDDLE_BUTTON_DOWN)
    {
        middleDown_ = true;
        SendEvent(displayIndex, players::InputEvent::Type::MouseDown, 2, 0, screenPoint);
    }
    if (flags & RI_MOUSE_MIDDLE_BUTTON_UP)
    {
        middleDown_ = false;
        SendEvent(displayIndex, players::InputEvent::Type::MouseUp, 2, 0, screenPoint);
    }
    if (flags & RI_MOUSE_WHEEL)
    {
        SendEvent(displayIndex, players::InputEvent::Type::Wheel, 0, wheelDelta, screenPoint);
    }
}

void InputRouter::SendMouseMove(POINT screenPoint, int displayIndex)
{
    if (insideDisplay_ != displayIndex)
    {
        if (insideDisplay_ >= 0)
        {
            LeaveIfInside("切换显示器");
        }
        insideDisplay_ = displayIndex;
        log::Info("InputRouter：开始向显示器 {} 转发鼠标输入", displayIndex);
    }
    SendEvent(displayIndex, players::InputEvent::Type::MouseMove, 0, 0, screenPoint);
}

void InputRouter::Tick()
{
    if (!started_)
    {
        return;
    }
    // 1) 限速冲刷：鼠标移动时 RawInput 包只置 pending，由这里按 16ms 节拍取最新光标位置补发
    if (pendingMove_ && GetTickCount64() - lastFlushTick_ >= kMoveIntervalMs)
    {
        pendingMove_ = false;
        lastFlushTick_ = GetTickCount64();
        POINT screenPoint = {};
        if (GetCursorPos(&screenPoint))
        {
            FlushMoveAt(screenPoint);
        }
    }

    // 2) 没有新鼠标事件时也要感知“暂停 / 光标被窗口挡住 / 显示器变化”，及时补发 LEAVE
    if (insideDisplay_ >= 0)
    {
        POINT screenPoint = {};
        int displayIndex = -1;
        std::string_view reason;
        if (!GetCursorPos(&screenPoint) ||
            !CheckBasicForwardable(screenPoint, displayIndex, reason))
        {
            pendingMove_ = false;
            LeaveIfInside(reason.empty() ? "光标状态无效" : reason);
        }
        else if (displayIndex != insideDisplay_)
        {
            pendingMove_ = false;
            LeaveIfInside("切换显示器");
        }
    }

    // 3) 键盘：暂停/切走桌面/权限关闭时给已按下的键补发 KeyUp（避免页面认为按键卡住）
    if (keyboardEnabled_ && !heldKeys_.empty())
    {
        std::string_view keyboardReason;
        if (!CanForwardKeyboard(keyboardReason))
        {
            ReleaseHeldKeys(keyboardReason);
        }
    }
}

bool InputRouter::CheckBasicForwardable(POINT screenPoint, int& displayIndex,
                                        std::string_view& reason) const
{
    displayIndex = -1;
    if (!player_)
    {
        reason = "没有启用的播放器";
        return false;
    }
    if (!player_->AcceptsPointer())
    {
        reason = "未授予 pointer 权限或当前播放器不接收指针输入";
        return false;
    }
    if (player_->IsPaused())
    {
        reason = "壁纸已暂停";
        return false;
    }
    displayIndex = FindDisplayForPoint(screenPoint);
    if (displayIndex < 0)
    {
        reason = "光标不在任何显示器内";
        return false;
    }
    if (!IsDesktopPoint(screenPoint))
    {
        reason = "光标不在桌面区域";
        return false;
    }
    return true;
}

int InputRouter::FindDisplayForPoint(POINT screenPoint) const
{
    // 按显示器矩形查找（虚拟屏坐标，副屏可能是负坐标；PtInRect 语义为左闭右开）
    for (std::size_t i = 0; i < monitors_.size(); ++i)
    {
        RECT rect = monitors_[i];
        if (PtInRect(&rect, screenPoint))
        {
            return static_cast<int>(i);
        }
    }
    return -1;
}

bool InputRouter::IsDesktopPoint(POINT screenPoint)
{
    // 用 WindowFromPoint 找光标下最上层的可见窗口，再取顶层根窗口：
    //   - raised(24H2+)：桌面树 Progman → SHELLDLL_DefView → SysListView32（全屏图标列表），
    //     宿主窗口也是 Progman 的子窗口，所以桌面区域的根窗口都是 Progman；
    //   - 经典结构：桌面根窗口是 WorkerW（或 Progman）。
    // 普通应用窗口、任务栏、桌面右键菜单等的根窗口是别的类名，直接判为不可转发。
    HWND hwnd = WindowFromPoint(screenPoint);
    if (!hwnd)
    {
        return false;
    }
    HWND root = GetAncestor(hwnd, GA_ROOT);
    if (!root)
    {
        root = hwnd;
    }
    wchar_t className[64] = {};
    if (GetClassNameW(root, className, 64) == 0)
    {
        return false;
    }
    if (wcscmp(className, L"Progman") == 0)
    {
        return true;
    }
    if (_wcsicmp(className, L"WorkerW") == 0)
    {
        return true;
    }
    return false;
}

HWND InputRouter::FindDesktopListView()
{
    // 常见路径：Progman → SHELLDLL_DefView → SysListView32（本机 26H2 raised 实测）
    HWND progman = FindWindowW(L"Progman", nullptr);
    if (progman)
    {
        HWND defView = FindWindowExW(progman, nullptr, L"SHELLDLL_DefView", nullptr);
        if (defView)
        {
            HWND listView = FindWindowExW(defView, nullptr, L"SysListView32", nullptr);
            if (listView)
            {
                return listView;
            }
        }
    }
    // 经典结构回退：DefView 可能挂在顶层 WorkerW 等其他窗口下
    DefViewSearch search;
    EnumWindows(EnumFindDesktopListProc, reinterpret_cast<LPARAM>(&search));
    return search.listView;
}

void InputRouter::ReleaseIconHitTest()
{
    if (listViewProcess_ && remoteHitTestInfo_)
    {
        VirtualFreeEx(listViewProcess_, remoteHitTestInfo_, 0, MEM_RELEASE);
    }
    if (listViewProcess_)
    {
        CloseHandle(listViewProcess_);
    }
    listViewProcess_ = nullptr;
    remoteHitTestInfo_ = nullptr;
    listViewHwnd_ = nullptr;
}

bool InputRouter::IsOverDesktopIcon(POINT screenPoint)
{
    // 1) 找到桌面图标 ListView（缓存 HWND；失效后重新查找）
    if (!listViewHwnd_ || !IsWindow(listViewHwnd_))
    {
        ReleaseIconHitTest();
        listViewHwnd_ = FindDesktopListView();
        if (!listViewHwnd_)
        {
            return false;  // 还没有桌面图标列表：视为没有命中图标
        }
    }
    // “显示桌面图标”关闭时 ListView 不可见 → 没有图标可点
    if (!IsWindowVisible(listViewHwnd_))
    {
        return false;
    }

    // 2) 惰性打开 explorer 进程并在其地址空间分配 LVHITTESTINFO
    //    （LVM_HITTEST 是 WM_USER 以上的消息，系统不会帮我们跨进程复制结构体指针；
    //     如果直接把本进程指针传过去，explorer 会访问非法内存导致消息失败甚至崩溃）
    if (!listViewProcess_)
    {
        DWORD processId = 0;
        GetWindowThreadProcessId(listViewHwnd_, &processId);
        HANDLE process = nullptr;
        if (processId != 0)
        {
            process = OpenProcess(PROCESS_VM_OPERATION | PROCESS_VM_READ | PROCESS_VM_WRITE,
                                  FALSE, processId);
        }
        if (!process)
        {
            if (!iconTestUnavailableLogged_)
            {
                iconTestUnavailableLogged_ = true;
                log::Warn("InputRouter：无法打开资源管理器进程做图标命中测试"
                          "（GetLastError={}），图标区域将不跳过转发",
                          GetLastError());
            }
            return false;
        }
        void* remote = VirtualAllocEx(process, nullptr, sizeof(LVHITTESTINFO),
                                      MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
        if (!remote)
        {
            const DWORD err = GetLastError();
            CloseHandle(process);
            if (!iconTestUnavailableLogged_)
            {
                iconTestUnavailableLogged_ = true;
                log::Warn("InputRouter：在资源管理器进程分配命中测试内存失败"
                          "（GetLastError={}），图标区域将不跳过转发",
                          err);
            }
            return false;
        }
        listViewProcess_ = process;
        remoteHitTestInfo_ = remote;
    }

    // 3) 写入客户端坐标（物理像素）→ SendMessageTimeout(LVM_HITTEST) → 读回 iItem
    LVHITTESTINFO info = {};
    info.pt = screenPoint;
    if (!ScreenToClient(listViewHwnd_, &info.pt))
    {
        // 窗口可能刚销毁（Explorer 重启）：释放缓存，下次重新查找
        ReleaseIconHitTest();
        return false;
    }

    SIZE_T transferred = 0;
    if (!WriteProcessMemory(listViewProcess_, remoteHitTestInfo_, &info, sizeof(info),
                            &transferred) ||
        transferred != sizeof(info))
    {
        // 进程退出（Explorer 重启）等：释放缓存，下次重新打开
        ReleaseIconHitTest();
        return false;
    }

    DWORD_PTR result = 0;
    const LRESULT sent = SendMessageTimeoutW(
        listViewHwnd_, LVM_HITTEST, 0, reinterpret_cast<LPARAM>(remoteHitTestInfo_),
        SMTO_ABORTIFHUNG | SMTO_BLOCK, 100, &result);
    if (!sent)
    {
        // 超时/失败时保守处理：按“命中图标”对待（不转发），避免误触发壁纸点击
        if (!iconTestTimeoutLogged_)
        {
            iconTestTimeoutLogged_ = true;
            log::Warn("InputRouter：桌面图标命中测试超时（按图标区域保守处理）");
        }
        return true;
    }
    iconTestTimeoutLogged_ = false;

    LVHITTESTINFO out = {};
    if (!ReadProcessMemory(listViewProcess_, remoteHitTestInfo_, &out, sizeof(out),
                           &transferred) ||
        transferred != sizeof(out))
    {
        ReleaseIconHitTest();
        return true;
    }
    // iItem >= 0 表示光标在某个图标（含图标与文字区域）上；-1 表示空白处
    return out.iItem >= 0;
}

void InputRouter::SendEvent(int displayIndex, players::InputEvent::Type type, int button,
                            int wheelDelta, POINT screenPoint)
{
    if (!player_ || displayIndex < 0 || static_cast<std::size_t>(displayIndex) >= monitors_.size())
    {
        return;
    }
    const RECT& rect = monitors_[static_cast<std::size_t>(displayIndex)];
    players::InputEvent event;
    event.type = type;
    event.displayIndex = static_cast<std::size_t>(displayIndex);
    event.button = button;
    event.wheelDelta = wheelDelta;
    // 屏幕坐标 → 显示器局部物理像素坐标（WebView2 Bounds 左上角为 0,0）
    event.x = static_cast<float>(screenPoint.x - rect.left);
    event.y = static_cast<float>(screenPoint.y - rect.top);
    event.mouseButtons = CurrentButtons();
    event.modifiers = CurrentModifiers();

    if (verboseLog_)
    {
        log::Info("InputRouter 转发：display={} type={} x={:.0f} y={:.0f} button={} wheel={} "
                  "buttons=0x{:X} mods=0x{:X}",
                  displayIndex, EventTypeName(type), event.x, event.y, button, wheelDelta,
                  event.mouseButtons, event.modifiers);
    }
    player_->OnInput(event);
}

void InputRouter::LeaveIfInside(std::string_view reason)
{
    if (insideDisplay_ < 0)
    {
        return;
    }
    const int oldDisplay = insideDisplay_;
    insideDisplay_ = -1;
    if (player_ && oldDisplay < static_cast<int>(monitors_.size()))
    {
        players::InputEvent event;
        event.type = players::InputEvent::Type::Leave;
        event.displayIndex = static_cast<std::size_t>(oldDisplay);
        event.mouseButtons = CurrentButtons();
        event.modifiers = CurrentModifiers();
        player_->OnInput(event);
    }
    log::Info("InputRouter：停止向显示器 {} 转发鼠标（原因：{}）", oldDisplay, reason);
}

void InputRouter::HandleRawKeyboard(const RAWKEYBOARD& keyboard)
{
    if (!started_ || !keyboardEnabled_)
    {
        return;
    }
    const std::uint32_t vk = keyboard.VKey;
    if (vk == 0 || vk == 0xFF)
    {
        return;  // 无效/假键
    }
    const bool isDown = (keyboard.Flags & RI_KEY_BREAK) == 0;  // RI_KEY_BREAK 置位表示抬起
    const bool extended = (keyboard.Flags & RI_KEY_E0) != 0;
    const std::uint32_t scanCode = keyboard.MakeCode & 0xFFu;
    const std::uint32_t keyId = (vk << 16) | (scanCode & 0xFFu) | (extended ? 0x100u : 0u);

    // 1) 修饰键/系统键真实状态：无论是否转发都要跟踪（全局 RawInput 旁路捕获）
    switch (vk)
    {
    case VK_SHIFT:
    case VK_LSHIFT:
    case VK_RSHIFT:
        shiftDown_ = isDown;
        break;
    case VK_CONTROL:
    case VK_LCONTROL:
    case VK_RCONTROL:
        ctrlDown_ = isDown;
        break;
    case VK_MENU:
    case VK_LMENU:
    case VK_RMENU:
        altDown_ = isDown;
        break;
    case VK_LWIN:
    case VK_RWIN:
        winDown_ = isDown;
        break;
    default:
        break;
    }

    auto suppress = [this, keyId](bool down) {
        const auto it = std::find(suppressedKeys_.begin(), suppressedKeys_.end(), keyId);
        if (down)
        {
            if (it == suppressedKeys_.end())
            {
                suppressedKeys_.push_back(keyId);
            }
        }
        else if (it != suppressedKeys_.end())
        {
            suppressedKeys_.erase(it);
        }
    };

    // 2) 过滤系统键/输入法/组合键（被动捕获，不拦截系统输入）：
    //    Win 键与 Win 组合、Alt+Tab / Alt+F4 / Alt+Esc、Ctrl+Shift+Esc、
    //    VK_PROCESSKEY（IME 正在处理）/VK_PACKET。
    const bool isWinKey = vk == VK_LWIN || vk == VK_RWIN;
    const bool isSystemShortcut = (vk == VK_TAB && altDown_) ||
                                  (vk == VK_F4 && altDown_) ||
                                  (vk == VK_ESCAPE && altDown_) ||
                                  (vk == VK_ESCAPE && ctrlDown_ && shiftDown_);
    if (vk == VK_PROCESSKEY || vk == VK_PACKET || isWinKey || winDown_ || isSystemShortcut)
    {
        suppress(isDown);
        return;
    }

    // 之前按下被过滤的键：它的抬起也忽略（保持成对）
    if (!isDown &&
        std::find(suppressedKeys_.begin(), suppressedKeys_.end(), keyId) != suppressedKeys_.end())
    {
        suppress(false);
        return;
    }

    // 3) 仅在授予 keyboard 权限、桌面激活（前台是桌面）、播放器可交互且未暂停时转发
    std::string_view reason;
    if (!CanForwardKeyboard(reason))
    {
        if (isDown)
        {
            suppress(true);  // 在其他窗口/暂停期间按下的键：不转发，抬起也忽略
        }
        return;
    }

    // 4) 维护按下中的键（repeat 判定 + 退出转发时补发 KeyUp）
    bool repeat = false;
    if (isDown)
    {
        const bool alreadyHeld = std::any_of(
            heldKeys_.begin(), heldKeys_.end(),
            [keyId](const HeldKey& key) { return key.id == keyId; });
        if (alreadyHeld)
        {
            repeat = true;
        }
        else
        {
            heldKeys_.push_back(HeldKey{keyId, vk, scanCode, extended});
        }
    }
    else
    {
        const auto it = std::find_if(
            heldKeys_.begin(), heldKeys_.end(),
            [keyId](const HeldKey& key) { return key.id == keyId; });
        if (it == heldKeys_.end())
        {
            return;  // 没转发过按下（例如在桌面未激活时按下），不发孤儿 KeyUp
        }
        heldKeys_.erase(it);
    }

    // 5) 转发给播放器（安全要求：不记录任何按键内容日志）
    players::InputEvent event;
    event.type = isDown ? players::InputEvent::Type::KeyDown : players::InputEvent::Type::KeyUp;
    event.keyCode = vk;
    event.scanCode = scanCode;
    event.extended = extended;
    event.repeat = repeat;
    event.modifiers = 0;
    if (shiftDown_) event.modifiers |= players::input_flags::kModifierShift;
    if (ctrlDown_) event.modifiers |= players::input_flags::kModifierCtrl;
    if (altDown_) event.modifiers |= players::input_flags::kModifierAlt;
    if (player_)
    {
        player_->OnInput(event);
    }
}

bool InputRouter::CanForwardKeyboard(std::string_view& reason) const
{
    if (!keyboardEnabled_)
    {
        reason = "未授予 keyboard 权限";
        return false;
    }
    if (!player_)
    {
        reason = "没有启用的播放器";
        return false;
    }
    if (!player_->AcceptsKeyboard())
    {
        reason = "当前壁纸未授予 keyboard 权限或播放器不接收键盘输入";
        return false;
    }
    if (player_->IsPaused())
    {
        reason = "壁纸已暂停";
        return false;
    }
    if (!IsDesktopForeground())
    {
        reason = "桌面未激活（前台不是桌面）";
        return false;
    }
    return true;
}

bool InputRouter::IsDesktopForeground()
{
    // 仅当桌面本身是前台窗口（Progman/WorkerW：点击桌面、Win+D 等）才视为“桌面激活”；
    // 普通应用窗口/输入框有焦点时不转发键盘，避免把按键注入到壁纸页面。
    HWND foreground = GetForegroundWindow();
    if (!foreground)
    {
        return false;
    }
    wchar_t className[64] = {};
    if (GetClassNameW(foreground, className, 64) == 0)
    {
        return false;
    }
    return wcscmp(className, L"Progman") == 0 || _wcsicmp(className, L"WorkerW") == 0;
}

void InputRouter::ReleaseHeldKeys(std::string_view)
{
    if (heldKeys_.empty())
    {
        return;
    }
    std::uint32_t modifiers = 0;
    if (shiftDown_) modifiers |= players::input_flags::kModifierShift;
    if (ctrlDown_) modifiers |= players::input_flags::kModifierCtrl;
    if (altDown_) modifiers |= players::input_flags::kModifierAlt;
    if (player_)
    {
        // 为之前转发过按下的键补发 KeyUp，避免页面认为按键一直按着
        for (const HeldKey& key : heldKeys_)
        {
            players::InputEvent event;
            event.type = players::InputEvent::Type::KeyUp;
            event.keyCode = key.vk;
            event.scanCode = key.scanCode;
            event.extended = key.extended;
            event.repeat = false;
            event.modifiers = modifiers;
            player_->OnInput(event);
        }
    }
    heldKeys_.clear();
}

void InputRouter::UpdateButtonStatesOnly(WORD buttonFlags)
{
    if (buttonFlags & RI_MOUSE_LEFT_BUTTON_DOWN)
    {
        leftDown_ = true;
    }
    if (buttonFlags & RI_MOUSE_LEFT_BUTTON_UP)
    {
        leftDown_ = false;
    }
    if (buttonFlags & RI_MOUSE_RIGHT_BUTTON_DOWN)
    {
        rightDown_ = true;
    }
    if (buttonFlags & RI_MOUSE_RIGHT_BUTTON_UP)
    {
        rightDown_ = false;
    }
    if (buttonFlags & RI_MOUSE_MIDDLE_BUTTON_DOWN)
    {
        middleDown_ = true;
    }
    if (buttonFlags & RI_MOUSE_MIDDLE_BUTTON_UP)
    {
        middleDown_ = false;
    }
}

std::uint32_t InputRouter::CurrentButtons() const
{
    std::uint32_t buttons = 0;
    if (leftDown_)
    {
        buttons |= players::input_flags::kMouseButtonLeft;
    }
    if (rightDown_)
    {
        buttons |= players::input_flags::kMouseButtonRight;
    }
    if (middleDown_)
    {
        buttons |= players::input_flags::kMouseButtonMiddle;
    }
    return buttons;
}

std::uint32_t InputRouter::CurrentModifiers() const
{
    std::uint32_t modifiers = 0;
    if (GetAsyncKeyState(VK_SHIFT) & 0x8000)
    {
        modifiers |= players::input_flags::kModifierShift;
    }
    if (GetAsyncKeyState(VK_CONTROL) & 0x8000)
    {
        modifiers |= players::input_flags::kModifierCtrl;
    }
    if (GetAsyncKeyState(VK_MENU) & 0x8000)
    {
        modifiers |= players::input_flags::kModifierAlt;
    }
    return modifiers;
}

}  // namespace lwp::host
