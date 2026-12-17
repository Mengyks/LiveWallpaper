// ============================================================================
//  host/input_router —— 全局鼠标输入路由（Step 2）
//
//  目标：让壁纸页面像正常网页一样响应鼠标移动、悬停、点击、滚轮、拖拽，
//  同时不干扰系统输入和桌面图标操作。
//
//  ---------------------------------------------------------------------------
//  为什么用 RawInput（RIDEV_INPUTSINK）
//  ---------------------------------------------------------------------------
//    壁纸宿主窗口位于 SHELLDLL_DefView 之下，鼠标消息被桌面 Shell 接收，
//    我们的窗口收不到 WM_MOUSEMOVE / WM_LBUTTONDOWN。RawInput 输入接收
//    （input sink）可以在不抢焦点、不拦截输入的前提下旁路监听全局鼠标：
//      - 被动观察：事件仍正常送给系统/其他窗口，我们只复制一份转发给页面；
//      - 不需要低级鼠标钩子（WH_MOUSE_LL）回调里做重活，也不会被系统静默移除。
//    注册在隐藏的控制窗口（LWPController）上，事件以 WM_INPUT 送达该窗口过程。
//
//  ---------------------------------------------------------------------------
//  处理流程（OnRawInput → HandleRawMouse）
//  ---------------------------------------------------------------------------
//    1) GetCursorPos 取光标屏幕坐标（物理像素；进程 Per-Monitor V2 DPI 感知）
//    2) 过滤（不可转发就发 LEAVE 并结束）：
//         - 没有播放器 / 播放器不接收输入（AcceptsInput=false，如 mpv）/ 已暂停
//         - 光标不在任何显示器矩形内
//         - WindowFromPoint 的顶层根窗口不是桌面（Progman 或 WorkerW）——
//           这样在浏览器、编辑器、任务栏等其他窗口上操作时不会误触发壁纸
//         - 光标位于桌面图标上（跨进程 LVM_HITTEST 命中测试）且未开启
//           “图标上转发”开关（默认关闭）——保证图标正常选中/双击
//    3) 坐标换算：屏幕坐标 → 所在显示器的局部物理像素坐标
//       （按显示器矩形 PtInRect 匹配，支持副屏负坐标；当前架构是每显示器一个
//       宿主窗口/播放器条目，span/duplicate 布局暂未支持，见 docs/PHASE1_PLAN.md）
//    4) 组装 InputEvent 调 Player::OnInput（WebPlayer 转成 WebView2 SendMouseInput）
//
//  ---------------------------------------------------------------------------
//  速率限制与状态日志
//  ---------------------------------------------------------------------------
//    - 鼠标移动最多每 16ms 转发一次：RawInput 高频包只更新“最近待转发位置”，
//      由 App 的 16ms 渲染定时器调用 Tick() 冲刷；按下/抬起/滚轮不节流、不丢失，
//      并且发送前会强制冲刷当前位置，保证页面坐标顺序正确。
//    - 输入事件本身不打日志（避免刷屏）：只在“开始向某显示器转发 / 停止转发”
//      状态切换时各记一条。调试用环境变量 LWP_INPUT_LOG=1 可打印每个转发事件。
//    - 环境变量 LWP_INPUT_OVER_ICONS=1 可临时打开“图标上同时转发”（后续设置界面接管）。
//
//  ---------------------------------------------------------------------------
//  键盘输入（Step 4 权限模型）
//  ---------------------------------------------------------------------------
//    - 默认关闭：仅当壁纸包 manifest permissions 含 keyboard（App 调 SetKeyboardEnabled(true)）
//      时注册 RawInput 键盘设备（RIDEV_INPUTSINK，被动捕获，不拦截系统按键）；
//    - 仅在“桌面激活”时转发：GetForegroundWindow 的类为 Progman/WorkerW（桌面被选中/
//      Win+D），其他应用有焦点时不转发；
//    - 过滤系统键/输入法：Win 键及 Win 组合、Alt+Tab、Alt+F4、Alt+Esc、Ctrl+Shift+Esc、
//      VK_PROCESSKEY（IME 处理中）/VK_PACKET 一律不转发（同时不会拦截，系统照常收到）；
//    - 退出转发状态（暂停、切走桌面、权限关闭、重挂/退出）时为已按下的键补发 KeyUp，
//      避免页面认为按键卡住；再次激活后重新同步修饰键状态；
//    - 安全要求：不记录任何按键内容日志（即使 LWP_INPUT_LOG=1 也不记录键盘事件）。
//      事件通过 Player::OnInput（KeyDown/KeyUp）交给 WebPlayer，以协议 v2 的 key 消息
//      推给已授权页面（并注入小脚本合成 DOM KeyboardEvent；不追求完整 IME/快捷键语义）。
// ============================================================================

#pragma once

#include "players/player.h"

#include <windows.h>

#include <cstdint>
#include <string_view>
#include <vector>

namespace lwp::host {

class InputRouter
{
public:
    InputRouter();
    ~InputRouter();

    InputRouter(const InputRouter&) = delete;
    InputRouter& operator=(const InputRouter&) = delete;

    // 注册 RawInput 鼠标设备（RIDEV_INPUTSINK，WM_INPUT 投递到 notifyWindow）。
    // 失败返回 false 并写日志（不影响壁纸显示，只是没有鼠标交互）。
    bool Start(HWND notifyWindow);

    // 注销 RawInput 鼠标设备并释放图标命中测试资源（幂等）
    void Stop();

    // 更新显示器布局（RebuildDesktop 成功后调用；下标与 DisplayIndex 一一对应）
    void SetMonitors(const std::vector<RECT>& monitors);

    // 设置当前播放器（不持有所有权，App 保证生命周期；nullptr = 没有播放器）
    void SetPlayer(players::Player* player);

    // 处理控制窗口收到的 WM_INPUT（lParam = HRAWINPUT）
    void OnRawInput(HRAWINPUT rawInput);

    // 由 App 的 16ms 渲染定时器调用：
    //   1) 冲刷被限速暂存的最后一次移动
    //   2) 暂停 / 播放器切换 / 光标离开桌面时补发 LEAVE（不依赖新的鼠标事件）
    void Tick();

    // 桌面重建 / 播放器切换 / 退出时清空内部状态（不发送 LEAVE/KeyUp：页面此时已卸载）
    void Reset();

    // Step 4 权限：启用/关闭键盘捕获（仅当壁纸包 manifest 授予 keyboard 权限时由 App 调用；
    // 默认关闭）。开启后注册 RawInput 键盘设备，但仅桌面前台激活时转发；不记录按键内容。
    void SetKeyboardEnabled(bool enabled);
    bool KeyboardEnabled() const { return keyboardEnabled_; }

    // 临时配置：是否在桌面图标区域也转发鼠标（默认 false，环境变量可覆盖）
    void SetForwardOverIcons(bool enabled) { forwardOverIcons_ = enabled; }
    bool ForwardOverIcons() const { return forwardOverIcons_; }

private:
    // 处理一条 RAWMOUSE（已确认是鼠标设备）
    void HandleRawMouse(const RAWMOUSE& mouse);
    // 处理一条 RAWKEYBOARD（Step 4）：修饰键跟踪/系统键过滤/桌面激活门控/转发/重复判定
    void HandleRawKeyboard(const RAWKEYBOARD& keyboard);
    // 当前是否允许转发键盘（权限 + 播放器可交互 + 未暂停 + 桌面前台激活）
    bool CanForwardKeyboard(std::string_view& reason) const;
    // 前台窗口是否为桌面（Progman / WorkerW）
    static bool IsDesktopForeground();
    // 为当前按下中的键补发 KeyUp 并清空状态（暂停/切走桌面/权限关闭/重挂时调用）
    void ReleaseHeldKeys(std::string_view reason);
    // 根据 keyboardEnabled_ 注册/注销 RawInput 键盘设备（幂等）
    void UpdateKeyboardDeviceRegistration();
    // 转发一次移动（做完整过滤 + 图标命中测试后发送；坐标由调用方在最新时刻取得）
    void FlushMoveAt(POINT screenPoint);
    // 处理按下/抬起/滚轮（不节流；自己再做一次过滤，被图标/窗口挡住则只更新状态）
    void HandleButtonWheel(POINT screenPoint, const RAWMOUSE& mouse);
    // 发送移动事件（要求调用方已通过全部过滤）；必要时先发 LEAVE 再进入新显示器
    void SendMouseMove(POINT screenPoint, int displayIndex);

    // 基础可转发判断（不含图标）：播放器存在且可交互、未暂停、点在显示器内、根窗口是桌面
    bool CheckBasicForwardable(POINT screenPoint, int& displayIndex, std::string_view& reason) const;
    // 光标所在显示器下标（找不到返回 -1）
    int FindDisplayForPoint(POINT screenPoint) const;
    // 光标是否位于桌面区域（顶层根窗口为 Progman 或 WorkerW）
    static bool IsDesktopPoint(POINT screenPoint);
    // 光标是否命中桌面图标（跨进程 LVM_HITTEST；失败策略见实现注释）
    bool IsOverDesktopIcon(POINT screenPoint);
    // 查找桌面图标 ListView（Progman→DefView→SysListView32；经典结构回退搜索）
    static HWND FindDesktopListView();
    // 释放跨进程命中测试资源（进程句柄 + 远程 LVHITTESTINFO 内存）
    void ReleaseIconHitTest();

    // 组装 InputEvent 并交给 Player::OnInput（屏幕坐标换算为显示器局部物理像素）
    void SendEvent(int displayIndex, players::InputEvent::Type type, int button, int wheelDelta,
                   POINT screenPoint);
    // 若当前处于“正在转发”状态，向该显示器补发 LEAVE 并写一条状态日志
    void LeaveIfInside(std::string_view reason);
    // 根据 RawInput 标志更新真实按键状态（不转发；光标在非桌面区域时保持状态同步）
    void UpdateButtonStatesOnly(WORD buttonFlags);
    std::uint32_t CurrentButtons() const;
    std::uint32_t CurrentModifiers() const;

    HWND notifyWindow_ = nullptr;      // RawInput 目标窗口（隐藏控制窗口）
    bool started_ = false;             // RawInput 是否已注册
    players::Player* player_ = nullptr;  // 当前播放器（借用，不持有）
    std::vector<RECT> monitors_;       // 显示器物理像素矩形（下标 = displayIndex）
    bool forwardOverIcons_ = false;    // 是否在桌面图标上转发（默认 false）
    bool verboseLog_ = false;          // LWP_INPUT_LOG=1：打印每个转发事件（调试）

    int insideDisplay_ = -1;           // 当前已进入转发的显示器下标（-1 = 未转发）
    bool pendingMove_ = false;         // 是否有待转发的新移动（由 Tick 在下一拍取最新光标位置发送）
    ULONGLONG lastFlushTick_ = 0;      // 上次转发移动的时间（GetTickCount64，限速 16ms）

    // RawInput 维护的真实按键状态（down/up 事件即使不转发也要更新）
    bool leftDown_ = false;
    bool rightDown_ = false;
    bool middleDown_ = false;

    // ---- 键盘（Step 4）----
    struct HeldKey
    {
        std::uint32_t id = 0;        // (vk<<16)|scan|extended 组合键，用于去重/查找
        std::uint32_t vk = 0;        // 虚拟键码
        std::uint32_t scanCode = 0;  // 扫描码
        bool extended = false;
    };

    bool keyboardEnabled_ = false;          // 是否授予 keyboard 权限（默认关闭）
    bool keyboardDeviceRegistered_ = false; // RawInput 键盘设备是否已注册
    bool shiftDown_ = false;                // 修饰键真实状态（RawInput 全局跟踪）
    bool ctrlDown_ = false;
    bool altDown_ = false;
    bool winDown_ = false;
    std::vector<HeldKey> heldKeys_;         // 已转发按下、尚未抬起的键（供补发 KeyUp/repeat 判定）
    std::vector<std::uint32_t> suppressedKeys_;  // 按下被过滤的键（配对忽略其抬起）

    // 桌面图标命中测试的跨进程资源（惰性初始化，Reset/Stop 释放）
    HWND listViewHwnd_ = nullptr;
    HANDLE listViewProcess_ = nullptr;
    void* remoteHitTestInfo_ = nullptr;
    bool iconTestUnavailableLogged_ = false;
    bool iconTestTimeoutLogged_ = false;
};

}  // namespace lwp::host
