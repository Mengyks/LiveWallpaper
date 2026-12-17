// ============================================================================
//  host/system_bus —— 系统状态总线（Step 3）
//
//  职责（全部在本进程主线程、无独立线程）：
//    1) 采集：时间（本地时间/UTC 偏移）、电源/电池（GetSystemPowerStatus）、
//       显示/DPI（主显示器物理像素 + GetDpiForSystem）、远程桌面（SM_REMOTESESSION）、
//       全屏/前台应用检测（GetForegroundWindow 窗口矩形覆盖整块显示器）、会话锁屏（WTS）；
//    2) 自动暂停条件：把 Fullscreen / Battery / Locked / RemoteSession 变化通过
//       onCondition 回调交给 App → PauseState 聚合（任一原因存在即暂停）；
//    3) 协议 v2 system 事件数据源：约 1Hz（本地秒变化）或任何字段变化时通过
//       onState 回调把 SystemState 快照交给 App → Player::OnSystemState。
//
//  调用方式：App 看门狗每 500ms 调 Poll()；收到 WM_WTSSESSION_CHANGE 锁屏/解锁调
//  SetSessionLocked()；收到 WM_DISPLAYCHANGE 重建后调 OnDisplayChanged()。
//
//  全屏检测规则：前台窗口（非本进程、非桌面/任务栏、可见、未最小化）的窗口矩形
//  覆盖其所在显示器整块区域（允许 1 像素误差）即视为全屏应用（覆盖无边框游戏/全屏视频）。
//  普通最大化窗口只覆盖工作区（不含任务栏），不会触发暂停；仅检查前台窗口，
//  后台置顶全屏窗口不覆盖的场景暂不处理（列入已知问题）。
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
    bool RefreshFullscreen();   // 前台全屏应用；返回是否变化
    bool RefreshTime();         // 本地时间/UTC；返回本地秒是否变化（触发 1Hz 快照）
    bool RefreshDisplay();      // 显示器/DPI；返回是否变化
    void UpdateConditions();    // 对比条件缓存，变化则回调 onCondition
    void EmitState();           // 回调 onState 当前快照
    static bool IsFullscreenWindow(HWND hwnd);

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
