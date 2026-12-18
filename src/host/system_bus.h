// ============================================================================
//  host/system_bus —— 系统状态总线（Step 3）
//
//  职责（全部在本进程主线程、无独立线程）：
//    1) 采集：时间（本地时间/UTC 偏移）、电源/电池（GetSystemPowerStatus）、
//       显示/DPI（主显示器物理像素 + GetDpiForSystem）、远程桌面（SM_REMOTESESSION）、
//       全屏/大面积遮挡检测（遍历顶层窗口：最大化 / 覆盖整块显示器 / ≥85% 面积）、会话锁屏（WTS）；
//    2) 自动暂停条件：把 Fullscreen / Battery / Locked / RemoteSession 变化通过
//       onCondition 回调交给 App → PauseState 聚合（任一原因存在即暂停）；
//    3) 协议 v2 system 事件数据源：约 1Hz（本地秒变化）或任何字段变化时通过
//       onState 回调把 SystemState 快照交给 App → Player::OnSystemState。
//
//  调用方式：App 看门狗每 500ms 调 Poll()；收到 WM_WTSSESSION_CHANGE 锁屏/解锁调
//  SetSessionLocked()；收到 WM_DISPLAYCHANGE 重建后调 OnDisplayChanged()。
//
//  “大面积遮挡”自动暂停规则（统一计入 Fullscreen 原因，协议 state.reasons 仍为 "fullscreen"）：
//  遍历所有可见顶层应用窗口（不只看前台窗口：大窗口被小窗口/菜单/任务栏暂时盖住时壁纸仍不可见），
//  任一窗口满足以下条件即暂停：
//    1) 被最大化（IsZoomed，覆盖工作区，任务栏可见）；
//    2) 窗口矩形覆盖整块显示器（±1 像素）：全屏视频/独占或边框全屏游戏/无边框全屏；
//    3) 窗口与所在显示器交集面积 ≥ 显示器面积 85%：手动拉大的大窗口/类全屏应用。
//  排除：本进程窗口、Shell 窗口（桌面/任务栏）、最小化窗口、DWM 披覆窗口（其他虚拟桌面/挂起
//  UWP）、以及工具/分层/不激活/穿透浮层（NVIDIA Overlay、WebView2 组合托管窗口、输入法等）。
//  多屏/跨屏窗口暂按“任一窗口覆盖任一显示器即全局暂停”处理（本机单屏，列入已知问题）。
//
//  测试开关：环境变量 LWP_TEST_ON_BATTERY=1 模拟电池供电（仅用于验证暂停原因聚合，
//  不改变真实电源状态）。
// ============================================================================

#pragma once

#include "core/host_state.h"
#include "core/pause_state.h"

#include <windows.h>

#include <functional>

namespace lwp::host {

class SystemBus
{
public:
    using ConditionCallback = std::function<void(core::PauseReason reason, bool active)>;
    using StateCallback = std::function<void(const core::SystemState& state)>;

    SystemBus();
    ~SystemBus();

    SystemBus(const SystemBus&) = delete;
    SystemBus& operator=(const SystemBus&) = delete;

    // 开始：保存回调并立即采集一次（初始条件成立时触发 onCondition，并推送首帧 onState）
    void Start(ConditionCallback onCondition, StateCallback onState);
    void Stop();

    // 每 500ms 调用：刷新远程会话/电源/全屏/时间；条件变化触发 onCondition；
    // 时间秒变化或任何字段变化时触发 onState（约 1Hz）
    void Poll();

    // 会话锁定/解锁（App 收到 WM_WTSSESSION_CHANGE 时调用）：更新状态、触发条件与快照
    void SetSessionLocked(bool locked);
    // 显示设置变化（App 收到 WM_DISPLAYCHANGE 后调用）：刷新显示信息并触发快照
    void OnDisplayChanged();

    const core::SystemState& State() const { return state_; }
    bool IsRunning() const { return started_; }

private:
    bool RefreshPower();        // 电源/电池；返回是否变化
    bool RefreshRemote();       // 远程桌面；返回是否变化
    bool RefreshFullscreen();   // 是否存在最大化/大面积遮挡的应用窗口；返回是否变化
    bool RefreshTime();         // 本地时间/UTC；返回本地秒是否变化（触发 1Hz 快照）
    bool RefreshDisplay();      // 显示器/DPI；返回是否变化
    void UpdateConditions();    // 对比条件缓存，变化则回调 onCondition
    void EmitState();           // 回调 onState 当前快照

    ConditionCallback onCondition_;
    StateCallback onState_;
    core::SystemState state_;
    bool started_ = false;
    bool hasEmitted_ = false;
    bool debugForceBattery_ = false;

    // 上次通知给 PauseState 的条件（只在变化时回调）
    bool prevFullscreen_ = false;
    bool prevBattery_ = false;
    bool prevLocked_ = false;
    bool prevRemote_ = false;
};

}  // namespace lwp::host
