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
//  JS 事件协议 v1（最小可用版本）
//  ---------------------------------------------------------------------------
//    宿主 → JS（PostWebMessageAsJson）：
//      {"version":1,"type":"state","paused":true|false}    暂停/恢复视频
//    JS → 宿主（WebMessageReceived）：
//      {"version":1,"type":"ready","video":{...}}          页面+视频元数据就绪
//      {"version":1,"type":"state","paused":true|false}    执行指令后的真实状态
//      {"version":1,"type":"error","message":"..."}        视频/播放错误
//    宿主收到 ready 后会把当前 paused_ 状态同步给该页面（重挂/Explorer 重启后状态不丢）；
//    宿主调用 SetPaused()（当前由 Ctrl+Alt+P 热键触发）时向所有 ready 页面广播 state。
//    消息均为扁平 JSON，Host 侧用简单的字符串字段提取（ExtractJsonStringField），
//    后续协议复杂化时再替换成正式 JSON 解析库。
//
//  ---------------------------------------------------------------------------
//  鼠标输入（Step 2）
//  ---------------------------------------------------------------------------
//    InputRouter 全局捕获鼠标并归一化为显示器局部物理像素坐标后调用本类 OnInput；
//    OnInput 调用 ICoreWebView2CompositionController::SendMouseInput 注入页面
//    （MOVE / LEFT/RIGHT/MIDDLE DOWN/UP / WHEEL / LEAVE），并在 CursorChanged
//    事件中尽力 SetCursor 跟随页面光标。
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

    // Web 页面可以接收交互输入（Step 2）：InputRouter 把归一化后的鼠标事件转给 OnInput，
    // 这里再调用 WebView2 的 SendMouseInput 注入页面（MOVE/DOWN/UP/WHEEL/LEAVE）。
    bool AcceptsInput() const override { return true; }
    void OnInput(const InputEvent& event) override;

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
        bool inputFailLogged = false;                    // SendMouseInput 失败只记一次日志（防刷屏）
        bool cursorLogged = false;                       // CursorChanged 日志只记一次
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
    // 处理 JS 通过 chrome.webview.postMessage 发来的 JSON 消息（ready/state/error）
    void OnWebMessage(std::size_t displayIndex, std::string_view json);
    // 向单个就绪页面发送当前暂停状态：{"version":1,"type":"state","paused":...}
    void SendStateTo(DisplayEntry& entry);
    // 关闭并释放一个条目的所有 WebView2 资源
    void CloseEntry(DisplayEntry& entry);

    Microsoft::WRL::ComPtr<ICoreWebView2Environment> env_;  // 浏览器环境（进程内共享）
    bool envRequested_ = false;  // 是否已发起环境创建（防重复）
    bool envReady_ = false;      // 环境已就绪
    bool envFailed_ = false;     // 环境创建失败（保持演示动画兜底）
    std::wstring assetDir_;      // 本地壁纸资源目录（映射为 https://wallpaper.local/）
    std::wstring entryPage_;     // 入口 HTML 相对路径（如 index.html）
    std::vector<std::unique_ptr<DisplayEntry>> entries_;  // 每台显示器一条
    std::size_t activeCount_ = 0;  // 已成功加载页面的显示器数量
    bool paused_ = false;          // 当前暂停状态（跨页面重建保留，页面 ready 时同步）
};

}  // namespace lwp::players
