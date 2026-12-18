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

#include "core/host_state.h"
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

// 输入事件的按键/修饰键位掩码（InputRouter 填充，播放器按需转换；
// 例如 WebPlayer 转成 COREWEBVIEW2_MOUSE_EVENT_VIRTUAL_KEYS）
namespace input_flags {

constexpr std::uint32_t kMouseButtonLeft = 1u << 0;    // 鼠标左键按下中
constexpr std::uint32_t kMouseButtonRight = 1u << 1;   // 鼠标右键按下中
constexpr std::uint32_t kMouseButtonMiddle = 1u << 2;  // 鼠标中键按下中
constexpr std::uint32_t kModifierShift = 1u << 0;      // Shift 按下
constexpr std::uint32_t kModifierCtrl = 1u << 1;       // Ctrl 按下
constexpr std::uint32_t kModifierAlt = 1u << 2;        // Alt 按下

}  // namespace input_flags

// 输入事件（Step 2 InputRouter 捕获全局鼠标后归一化，交给 Player::OnInput）
struct InputEvent
{
    enum class Type
    {
        MouseMove,
        MouseDown,
        MouseUp,
        Wheel,
        KeyDown,  // 键盘按下（Step 4）
        KeyUp,    // 键盘抬起（Step 4）
        Leave     // 光标离开壁纸/暂停/被图标或窗口挡住：页面应结束悬停
    };

    Type type = Type::MouseMove;
    std::size_t displayIndex = 0;  // 目标显示器下标（与 DisplayTarget::displayIndex 一致）
    int button = 0;                // 鼠标按键：0=左 1=右 2=中（Down/Up 事件用）
    int wheelDelta = 0;            // 垂直滚轮增量（WM_MOUSEWHEEL 语义：120 为一格，正=向前/上）
    float x = 0.0f;                // 相对目标显示器左上角的物理像素坐标
    float y = 0.0f;
    std::uint32_t mouseButtons = 0;  // 事件发生时按下的鼠标键（input_flags::kMouseButton*）
    std::uint32_t modifiers = 0;     // Shift/Ctrl/Alt（input_flags::kModifier*）
    std::uint32_t keyCode = 0;       // 虚拟键码 VK_*（键盘事件）
    std::uint32_t scanCode = 0;      // 物理扫描码（键盘事件；DOM code 映射用）
    bool extended = false;           // 键盘扩展键（右 Ctrl/Alt、方向键等）
    bool repeat = false;             // 键盘自动重复（重复的 KeyDown）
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
    // reason 为逗号分隔的暂停原因标识（Step 3 起由 PauseState 聚合，如 "user,fullscreen"；
    // 未暂停时为空），用于日志与协议 v2 state.reasons。
    virtual void SetPaused(bool paused, std::string_view reason = {}) = 0;
    virtual bool IsPaused() const = 0;

    // 是否已有内容生效并覆盖显示（此时 App 跳过底层演示动画的 Present 并隐藏演示 visual）
    virtual bool HasActiveContent() const = 0;

    // Step 4 权限模型：内容是否被授权接收指针/键盘输入（授权来源：壁纸包 manifest 的
    // permissions 字段；默认拒绝）。InputRouter 据此决定是否转发鼠标/键盘事件。
    virtual bool AcceptsPointer() const { return false; }
    virtual bool AcceptsKeyboard() const { return false; }

    // 宿主服务事件入口：鼠标（Step 2）与键盘（Step 4）事件都分发到这里。
    // 不需要输入的播放器保持默认空实现即可（mpv/scene 播放器可按需覆盖）。
    virtual void OnInput(const InputEvent&) {}

    // ---- Step 3 宿主服务事件（默认空实现，不支持的服务可忽略）----
    // 运行时音量/静音（0..100；由外部控制端下发，例如 MSLiveWallpaper UI 经 IPC）。
    // 默认空实现：不支持独立音量控制的播放器忽略即可；宿主负责在重建后重新下发。
    virtual void SetVolume(int volume, bool muted) { (void)volume; (void)muted; }

    // Web 动画帧率上限（fps；0=不限）。默认空实现：视频/GIF/静态图片保持自身帧率。
    virtual void SetFrameLimit(int fps) { (void)fps; }

    // 壁纸属性值（初始化与变更）：键 → JSON 值；WebPlayer 转成协议 v2 properties 事件
    virtual void OnPropertiesChanged(const core::PropertyValues&) {}
    // 系统音频频谱帧（128 段 0..1，约 30Hz）；仅拥有 system-audio 权限的 WebPlayer 投递
    virtual void OnAudioFrame(const core::AudioFrame&) {}
    // 系统状态快照（时间/电源/显示/会话/全屏，约 1Hz 或变化时）；WebPlayer 转成 system 事件
    virtual void OnSystemState(const core::SystemState&) {}

    // 宿主看门狗巡检（App 的 500ms 看门狗调用，默认空实现）。
    // WebPlayer 用它确保组合托管顶层窗口保持鼠标命中穿透（WS_EX_TRANSPARENT），
    // 防止 WebView2 自建窗口盖在桌面上吞掉桌面右键/图标点击。
    virtual void OnWatchdog() {}
};

}  // namespace lwp::players
