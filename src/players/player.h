// ============================================================================
//  players/player —— 播放器抽象接口（所有壁纸类型统一生命周期）
//
//  为什么需要抽象：
//    壁纸类型会越来越多：web（WebView2）、video（mpv 子进程）、未来 scene（D3D11）。
//    App 不应该知道每种播放器的内部细节，只通过本接口驱动：
//      Start(包) → [每台显示器] Attach(目标) → ... → DetachAll() → ... → Shutdown()
//    暂停/恢复、是否有内容生效、输入事件入口也统一在这里。
//
//  两类接口别混淆：
//    1) 宿主侧接口（本文件）：App / RenderHost / DesktopLayer 驱动 Player。
//    2) 内容侧接口（JS 事件协议）：壁纸页面通过 chrome.webview 桥与宿主通信。
//
//  新增一种播放器的步骤：
//    1) 实现 Player 的纯虚方法（参考 WebPlayer / VideoPlayer）；
//    2) 在 PlayerRegistry::Create 里按 package.type 注册；
//    3) 如果内容需要特殊渲染资源（如 DComp overlay visual），在 Attach 里用
//       DisplayTarget 提供的 overlayVisual / dcomp；如果使用自己的子窗口（如 mpv），
//       则忽略 overlayVisual（注意通知宿主隐藏底层演示动画，App 通过
//       HasActiveContent() 自动处理）。
// ============================================================================

#pragma once

#include "core/wallpaper_package.h"

#include <windows.h>
#include <dcomp.h>

#include <cstddef>
#include <cstdint>
#include <string_view>

namespace lwp::players {

// 一台显示器的挂载目标（由 App 在 RebuildDesktop 时组装）
struct DisplayTarget
{
    std::size_t displayIndex = 0;                // 显示器下标（与 monitors 列表一致）
    HWND hwnd = nullptr;                         // 桌面挂载层创建的宿主窗口
    RECT monitorRect = {};                       // 显示器物理像素矩形（虚拟屏坐标）
    IDCompositionVisual* overlayVisual = nullptr;  // RenderHost 在演示 visual 之上创建的空叠加 visual
                                                   // （WebView2 用；基于子窗口的播放器可忽略）
    IDCompositionDevice* dcomp = nullptr;         // 宿主 DComp 设备（改 visual 后需 Commit）
};

// 输入事件（Step 2 InputRouter 接入时使用；当前所有 Player 的 OnInput 都是空实现）
struct InputEvent
{
    enum class Type
    {
        MouseMove,
        MouseDown,
        MouseUp,
        Wheel,
        KeyDown,
        KeyUp,
        Leave
    };

    Type type = Type::MouseMove;
    int button = 0;        // 鼠标按键：0=左 1=右 2=中
    int wheelDelta = 0;    // 滚轮增量
    float x = 0.0f;        // 相对显示器左上角的物理像素坐标
    float y = 0.0f;
    std::uint32_t keyCode = 0;  // 虚拟键码（键盘事件用）
};

// 播放器抽象：由 PlayerRegistry 按壁纸包 type 创建，App 只持有本接口指针
class Player
{
public:
    virtual ~Player() = default;

    // 壁纸类型标识，与 wallpaper.json 的 type 一致（如 L"web" / L"video"）
    virtual const wchar_t* Type() const = 0;

    // 准备播放器（同步部分；可能发起异步初始化）。返回 false 表示无法使用，App 回退演示动画。
    // 注意：返回 true 也不代表画面立刻生效，需要看 HasActiveContent()。
    virtual bool Start(const core::WallpaperPackage& package) = 0;

    // 为某台显示器挂载内容。宿主重建（重挂热键 / Explorer 重启 / 显示变化）后
    // App 会对每台显示器重新调用；单台失败不致命，底层演示动画兜底。
    virtual void Attach(const DisplayTarget& target) = 0;

    // 卸载所有显示器的内容（宿主窗口重建/销毁前调用；保留播放器环境以便快速重绑）
    virtual void DetachAll() = 0;

    // 释放播放器全部资源（退出时调用；幂等）
    virtual void Shutdown() = 0;

    // 暂停/恢复。状态由播放器保存，重建/重挂后的新内容会自动同步当前暂停状态。
    // reason 只用于日志（如 "hotkey"）。
    virtual void SetPaused(bool paused, std::string_view reason = {}) = 0;
    virtual bool IsPaused() const = 0;

    // 是否已有内容生效并覆盖显示（此时 App 跳过底层演示动画的 Present 并隐藏演示 visual）
    virtual bool HasActiveContent() const = 0;

    // 宿主服务事件入口：Step 2 的 InputRouter 会把鼠标事件分发到这里。
    // 不需要输入的播放器保持默认空实现即可。
    virtual void OnInput(const InputEvent&) {}
};

}  // namespace lwp::players
