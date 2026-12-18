// ============================================================================
//  players/web/web_player —— 同进程 WebView2 视频壁纸播放器
//
//  为什么用 WebView2 的 composition hosting（视觉托管）而不是 windowed 模式：
//    - windowed：CreateCoreWebView2Controller(hwnd) 会在宿主窗口里创建一个子 HWND，
//      它要参与 HWND z 序，还会和宿主窗口的 WS_EX_LAYERED + DComp 内容打架；
//    - composition：CreateCoreWebView2CompositionController(hwnd) 不创建子窗口，
//      而是让 WebView2 把自己的 DComp visual 树挂到我们提供的 IDCompositionVisual 上。
//      这样 WebView2 画面只是 RenderHost visual 树里的一个子图层：
//        宿主窗口(HWND 树) → DComp target → 演示 visual → overlay visual → WebView2 画面
//      HWND 层完全不需要为 WebView2 改动。
//
//  ---------------------------------------------------------------------------
//  WebView2 的几个角色（不要和 HWND 混淆）
//  ---------------------------------------------------------------------------
//    ICoreWebView2Environment        ：浏览器进程/配置/用户数据目录，整个进程共享一个
//    ICoreWebView2CompositionController：每台显示器一个的“视觉控制器”，负责绑定 visual、
//                                        输入转发、RootVisualTarget 等
//    ICoreWebView2Controller         ：同一个控制器对象同时实现的通用接口（Q I 得到），
//                                        负责 Bounds / IsVisible / Close
//    ICoreWebView2                   ：网页本身（导航、事件、设置）；SetVirtualHostNameToFolderMapping
//                                        在扩展接口 ICoreWebView2_3 上
//
//  ---------------------------------------------------------------------------
//  一次挂载的异步状态机（所有回调都回到 UI 线程，靠消息循环派发）
//  ---------------------------------------------------------------------------
//    Start(assetDir)  → envRequested_=true，发起环境创建
//        环境回调成功 → envReady_=true → 对所有先到的 Attach 条目发起 CreateController
//        环境回调失败 → envFailed_=true（上层保持演示动画兜底）
//
//    Attach(index, hwnd, rect, overlayVisual, dcomp)
//        → 记录 DisplayEntry（保存 HWND、显示器矩形、overlay visual、DComp 设备）
//        → 若环境已就绪立即 CreateController；否则等环境回调里补发
//
//    CreateController
//        → env3->CreateCoreWebView2CompositionController(hwnd, 回调)
//        → 回调 OnControllerCreated：
//             QI 到 ICoreWebView2Controller
//             put_RootVisualTarget(overlayVisual) → dcomp->Commit()
//             put_Bounds(物理像素) / put_IsVisible(TRUE)
//             get_CoreWebView2 → QI ICoreWebView2_3 → 虚拟主机映射
//             add_NavigationCompleted（成功 → active，通知上层可停演示动画）
//             add_ProcessFailed（失败 → 回退演示动画）
//             Navigate("https://wallpaper.local/index.html")
//
//    DetachAll（宿主重建 / Explorer 重启 / 退出）
//        → 逐个 CloseEntry：解绑事件、清空 RootVisualTarget、Close 控制器、释放 ComPtr
//
//  ---------------------------------------------------------------------------
//  JS 事件协议 v2（Step 3 起；宿主发送 version=2，接收 version=1/2 兼容旧页面）
//  ---------------------------------------------------------------------------
//  宿主 → JS（PostWebMessageAsJson）：
//    {"version":2,"type":"state","paused":bool,"reasons":["user",...],"fpsLimit":30}   暂停/恢复 + 原因 + 帧率上限（0=不限）
//    {"version":2,"type":"properties","values":{...}}                   属性当前值（ready 初始化 + 变更通知）
//    {"version":2,"type":"audio","bands":[128 个数 0..1]}                音频频谱（约 30Hz；需 system-audio 权限；暂停时停发）
//    {"version":2,"type":"system","time":{...},"power":{...},"display":{...},"session":{...},"fullscreen":bool}
//                                                                        系统状态（约 1Hz 或变化时）
//  JS → 宿主（WebMessageReceived）：
//    {"version":1|2,"type":"ready",...}               页面就绪（宿主回发 state/properties/system，之后推送 audio）
//    {"version":1|2,"type":"state","paused":bool}     页面回传实际状态（仅日志）
//    {"version":1|2,"type":"error","message":"..."}   页面错误
//  使用 common/json 完整解析（不再用简化字符串提取）；非法 JSON / 非对象 / 未知类型 /
//  不支持的版本只写告警日志并忽略，不会崩溃。收到 ready 后同步当前暂停状态/属性/系统状态
//  （重挂/Explorer 重启后状态不丢）；暂停状态（SetPaused）向所有 ready 页面广播 state。
//
//  ---------------------------------------------------------------------------
//  鼠标输入（Step 2）
//  ---------------------------------------------------------------------------
//    InputRouter 全局捕获鼠标并归一化为显示器局部物理像素坐标后调用本类 OnInput；
//    OnInput 调用 ICoreWebView2CompositionController::SendMouseInput 注入页面
//    （MOVE / LEFT/RIGHT/MIDDLE DOWN/UP / WHEEL / LEAVE），并在 CursorChanged
//    事件中尽力 SetCursor 跟随页面光标。
//    注意：composition controller 仍会在 WebView2 浏览器进程里创建一个顶层托管窗口
//    （Chrome_WidgetWin_1，全屏可见），必须给它加 WS_EX_TRANSPARENT 让系统鼠标命中穿透，
//    否则它会盖住桌面/图标层导致桌面右键与图标点击全部失效（见 web_player.cpp 的
//    EnsureBrowserWindowClickThrough / OnWatchdog）。
//
//  ---------------------------------------------------------------------------
//  权限模型与安全策略（Step 4）
//  ---------------------------------------------------------------------------
//    壁纸页面视为不可信内容；权限只来自 wallpaper.json 的 permissions（默认全部拒绝）：
//      pointer      → AcceptsPointer()：InputRouter 仅在此权限下转发鼠标
//      keyboard     → AcceptsKeyboard()：InputRouter 仅在此权限下转发键盘；
//                     本类在页面注入键盘适配脚本，把协议 v2 `key` 消息合成为 DOM KeyboardEvent
//      microphone   → PermissionRequested：仅虚拟主机来源 + 此权限时允许 MICROPHONE，其余拒绝
//      network      → 允许外部 http/https/ws/wss 资源请求与 LOCAL/LOOPBACK_NETWORK 权限；否则拦截（403）
//      system-audio → 允许推送 audio 频谱事件（Step 3）
//    所有页面统一启用的安全策略：
//      - 顶层导航仅允许 https://wallpaper.local/（外链导航一律取消）
//      - 新窗口（window.open）一律拒绝（NewWindowRequested Handled=TRUE）
//      - 下载一律取消（DownloadStarting Cancel=TRUE）
//      - 禁用上下文菜单 / DevTools / 脚本对话框 / 状态栏 / 缩放
//      - Web 消息保持启用（协议 v2 需要）；不记录按键内容/音频内容；仅记录授权/拒绝来源
// ============================================================================

#pragma once

#include "players/player.h"

#include <WebView2.h>
#include <wrl/client.h>

#include <cstddef>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

namespace lwp::players {

// 同进程 WebView2 播放器（Player 接口的 "web" 实现）：
// 使用 composition hosting 把 HTML 内容挂进宿主窗口的 DComp visual 树。
// 可加载任意本地 HTML 页面/目录（虚拟主机映射到 https://wallpaper.local/）；
// 壁纸包根目录 = package.root，入口 = package.entry。
// JS 事件协议 v1 见下方说明。
class WebPlayer final : public Player
{
public:
    WebPlayer() = default;
    ~WebPlayer() override;  // 析构时 Shutdown

    WebPlayer(const WebPlayer&) = delete;
    WebPlayer& operator=(const WebPlayer&) = delete;

    const wchar_t* Type() const override { return L"web"; }

    // 启动并异步创建 WebView2 环境：
    //   package.root  ：虚拟主机根目录（映射为 https://wallpaper.local/）
    //   package.entry ：入口 HTML 相对路径（如 index.html）
    // 返回 false 表示参数为空或同步调用失败；异步失败会写日志并保持未就绪状态。
    bool Start(const core::WallpaperPackage& package) override;

    // 关闭所有控制器与 WebView2 环境（退出时调用；幂等）
    void Shutdown() override;

    // 为某台显示器创建 WebView2 控制器并挂到 target.overlayVisual（异步完成）。
    // overlayVisual 必须来自同一个 dcomp 设备，且已在 visual 树中（RenderHost::CreateOverlayVisual）。
    void Attach(const DisplayTarget& target) override;

    // 卸载所有显示器的控制器（宿主窗口重建/销毁前调用；保留 WebView2 环境以便快速重绑）
    void DetachAll() override;

    // 至少一台显示器已成功加载页面（此时 App 会暂停底层演示动画并隐藏演示 visual）
    bool HasActiveContent() const override { return activeCount_ > 0; }

    // 设置暂停/恢复状态并向所有已就绪页面发送 state 事件（reason 只用于日志）。
    // 状态保存在 paused_ 中：之后新加载/重建的页面在 ready 时自动同步当前状态。
    void SetPaused(bool paused, std::string_view reason = {}) override;
    bool IsPaused() const override { return paused_; }

    // 设置 Web 动画帧率上限（fps；0=不限，默认 30）。通过 state.fpsLimit 通知已就绪页面，
    // 新页面 ready 时自动同步；注入的 kFrameLimitScript 据此调整 rAF 节流门限。
    void SetFrameLimit(int fps) override;

    // Step 4 权限模型：是否授权接收指针/键盘输入（来自 wallpaper.json permissions，默认拒绝）
    bool AcceptsPointer() const override { return pointerAllowed_; }
    bool AcceptsKeyboard() const override { return keyboardAllowed_; }

    // 宿主输入事件（Step 2 鼠标 / Step 4 键盘）：鼠标调 SendMouseInput 注入页面；
    // 键盘以协议 v2 `key` 消息广播给已授权页面（适配脚本再合成 DOM KeyboardEvent）。
    void OnInput(const InputEvent& event) override;

    // Step 3 宿主服务事件：
    //   properties → 保存当前值并广播给已 ready 页面（页面 ready 时会自动补发）
    //   audio      → 仅当包有 system-audio 权限、未暂停且页面 ready 时广播（约 30Hz）
    //   system     → 保存快照并广播给已 ready 页面（页面 ready 时补发）
    void OnPropertiesChanged(const core::PropertyValues& values) override;
    void SetVolume(int volume, bool muted) override;
    void OnAudioFrame(const core::AudioFrame& frame) override;
    void OnSystemState(const core::SystemState& state) override;

    // App 看门狗巡检（每 500ms）：确保 WebView2 组合托管顶层窗口保持鼠标穿透
    void OnWatchdog() override;

private:
    // 每台显示器一条记录（生命周期与对应宿主窗口绑定）
    struct DisplayEntry
    {
        std::size_t index = 0;  // 显示器下标（与 monitor 列表一致）
        HWND hwnd = nullptr;    // 宿主窗口（parentWindow；窗口销毁后此控制器必须关闭）
        RECT rect = {};         // 显示器物理像素矩形（put_Bounds 用其宽高）
        // 用 ComPtr 持有引用：即使 App 先释放了 RenderHost 的槽位，只要这里还没清，
        // visual/dcomp 对象仍然存活，避免回调里访问悬空对象。
        Microsoft::WRL::ComPtr<IDCompositionVisual> rootVisual;  // 默认宿主 visual 的叠加层
        Microsoft::WRL::ComPtr<IDCompositionDevice> dcomp;       // 设置 RootVisualTarget 后要 Commit
        Microsoft::WRL::ComPtr<ICoreWebView2CompositionController> compController;
        Microsoft::WRL::ComPtr<ICoreWebView2Controller> controller;  // compController QI 得到
        Microsoft::WRL::ComPtr<ICoreWebView2> webview;               // CoreWebView2 对象
        EventRegistrationToken navToken = {};            // NavigationCompleted 事件订阅令牌
        EventRegistrationToken processFailedToken = {};  // ProcessFailed 事件订阅令牌
        EventRegistrationToken webMessageToken = {};     // WebMessageReceived（JS 消息）订阅令牌
        EventRegistrationToken cursorToken = {};         // CursorChanged（页面光标变化）订阅令牌
        bool controllerRequested = false;                // 是否已发起控制器创建（防重复发起）
        bool active = false;                             // 页面是否加载成功（计入 activeCount_）
        bool ready = false;                              // JS 是否已上报 ready（可接收 state 事件）
        bool suspended = false;                          // 暂停时已 TrySuspend 挂起（降低内存）
        bool suspendPending = false;                     // TrySuspend 异步调用进行中
        bool inputFailLogged = false;                    // SendMouseInput 失败只记一次日志（防刷屏）
        bool cursorLogged = false;                       // CursorChanged 日志只记一次
        bool audioLogged = false;                        // 开始推送 audio 频谱的日志只记一次
        bool audioFailLogged = false;                    // audio 发送失败只记一次
        bool systemLogged = false;                       // 开始推送 system 状态的日志只记一次
        bool keyboardFailLogged = false;                 // key 发送失败只记一次（不记录按键内容）
        // 安全策略拦截日志：每类只记一次，避免恶意页面刷屏
        bool blockedNavLogged = false;                   // 外链导航被拒
        bool blockedWindowLogged = false;                // 新窗口被拒
        bool blockedDownloadLogged = false;              // 下载被拒
        bool blockedNetworkLogged = false;               // 外部网络请求被拒
    };

    // 按显示器下标查找记录（异步回调里不保存裸指针，避免 DetachAll/erase 后悬空）
    DisplayEntry* FindEntry(std::size_t displayIndex);
    // 环境就绪后，给所有尚未发起创建的条目补发控制器创建
    void CreateControllersWhenReady();
    // 发起 CreateCoreWebView2CompositionController（异步）
    void CreateController(DisplayEntry& entry);
    // 控制器创建完成回调：绑定 visual、设置尺寸、注册事件、导航
    void OnControllerCreated(std::size_t displayIndex, ICoreWebView2CompositionController* comp);
    // 维护 active 状态与 activeCount_（页面成功加载/进程失败/关闭时调用）
    void SetEntryActive(DisplayEntry& entry, bool active);
    // 处理 JS 通过 chrome.webview.postMessage 发来的 JSON 消息（协议 v2，兼容 v1）
    void OnWebMessage(std::size_t displayIndex, std::string_view json);
    // 协议 v2 消息构造（UTF-8 JSON → 宽字符，直接交给 PostWebMessageAsJson）
    std::wstring BuildStateJson() const;
    std::wstring BuildPropertiesJson() const;
    std::wstring BuildSystemJson(const core::SystemState& state) const;
    std::wstring BuildVolumeJson() const;
    // 向单个就绪页面发送：state（暂停状态+原因）/ properties（属性值）/ system（系统快照）/ volume（音量）
    void SendStateTo(DisplayEntry& entry);
    void SendPropertiesTo(DisplayEntry& entry);
    void SendSystemTo(DisplayEntry& entry);
    void SendVolumeTo(DisplayEntry& entry);
    // 挂起/恢复一个条目的 WebView2（暂停时降低内存占用；通过 TrySuspend/Resume + 内存目标级别）
    void SetEntrySuspended(DisplayEntry& entry, bool suspend);
    // 关闭并释放一个条目的所有 WebView2 资源
    void CloseEntry(DisplayEntry& entry);
    // 给本进程 WebView2 组合托管的顶层窗口加 WS_EX_TRANSPARENT（鼠标命中穿透到下方桌面）
    void EnsureBrowserWindowClickThrough();

    Microsoft::WRL::ComPtr<ICoreWebView2Environment> env_;  // 浏览器环境（进程内共享）
    bool envRequested_ = false;  // 是否已发起环境创建（防重复）
    bool envReady_ = false;      // 环境已就绪
    bool envFailed_ = false;     // 环境创建失败（保持演示动画兜底）
    std::wstring assetDir_;      // 本地壁纸资源目录（映射为 https://wallpaper.local/）
    std::wstring entryPage_;     // 入口 HTML 相对路径（如 index.html）
    std::vector<std::unique_ptr<DisplayEntry>> entries_;  // 每台显示器一条
    std::size_t activeCount_ = 0;  // 已成功加载页面的显示器数量
    bool paused_ = false;          // 当前暂停状态（跨页面重建保留，页面 ready 时同步）
    std::string pauseReasons_;     // 当前暂停原因 CSV（跨重挂保留；state.reasons 用）
    int frameLimitFps_ = 30;       // rAF 帧率上限（0=不限；state.fpsLimit 下发）
    bool hasVolume_ = false;       // 是否收到音量控制（未收到时不向页面发 volume 事件）
    int volume_ = 100;             // 运行时音量 0..100
    bool muted_ = false;           // 运行时静音
    // Step 4 权限模型：来自 wallpaper.json permissions（默认全部拒绝）
    bool pointerAllowed_ = false;      // pointer：InputRouter 是否转发鼠标
    bool keyboardAllowed_ = false;     // keyboard：是否转发键盘 + 注入键盘适配脚本
    bool microphoneAllowed_ = false;   // microphone：是否允许 WebView2 麦克风权限请求
    bool networkAllowed_ = false;      // network：是否允许外部网络资源请求
    bool systemAudioAllowed_ = false;  // system-audio：是否投递 audio 频谱事件
    bool hasProperties_ = false;       // 是否已收到属性值（App 在属性定义非空时推送）
    core::PropertyValues propertyValues_;  // 最近一次属性值（页面 ready 时补发）
    bool hasSystemState_ = false;      // 是否已有系统状态快照
    core::SystemState lastSystemState_;  // 最近一次系统状态快照（页面 ready 时补发）
    bool clickThroughLogged_ = false;  // 已记录“WebView2 窗口鼠标穿透”日志
    ULONGLONG lastClickThroughLogTick_ = 0;  // 重新应用穿透样式时的日志节流
};

}  // namespace lwp::players
