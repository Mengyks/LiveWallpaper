// ============================================================================
//  core/app 实现 —— 主服务（同进程阶段）
//
//  这个文件是整个程序的“总线”：它不关心具体 API 细节，只负责编排
//  DesktopLayer（HWND/桌面挂载）、RenderHost（D3D/DComp 演示画面）、
//  Player（WebView2 / mpv 等播放器，由 PlayerRegistry 按壁纸包类型创建）
//  三个模块，并处理定时器与系统事件。
//
//  ---------------------------------------------------------------------------
//  1. 窗口与线程模型
//  ---------------------------------------------------------------------------
//    - 整个程序只有主线程（UI 线程）驱动界面；WebView2 的异步回调通过消息循环
//      回到主线程执行；VideoPlayer 的 mpv IPC 有独立读取线程（只更新原子状态/写日志）。
//    - 两类窗口：
//        a) 控制窗口（LWPController）：隐藏的顶层窗口。
//           负责收 TaskbarCreated 广播（只发给顶层窗口）、热键、定时器、
//           WM_DISPLAYCHANGE、WM_POWERBROADCAST、WM_WTSSESSION_CHANGE，
//           以及 RawInput 的 WM_INPUT（鼠标输入旁路捕获，Step 2）。
//        b) 宿主窗口（LWPHostWindow，由 DesktopLayer 创建）：
//           每个显示器一个，WS_CHILD 挂在 Progman（或经典 WorkerW）下，
//           画面上屏靠 RenderHost 的 DComp visual 树 + Player 的内容
//           （WebView2 挂 overlay visual；mpv 在宿主窗口内创建子窗口）。
//
//  ---------------------------------------------------------------------------
//  2. 两个定时器
//  ---------------------------------------------------------------------------
//    - 16ms 渲染定时器（kTimerRender）：
//        播放器内容未生效时调用 RenderHost::RenderFrame() 画演示动画；
//        内容生效后隐藏演示 visual 并 return，不再 Present 底层交换链（省电）。
//        内容失效（页面加载失败/mpv 退出）时恢复演示 visual 并继续画兜底动画。
//    - 500ms 看门狗（kTimerWatchdog）：
//        1) 图形设备没就绪 → 重试 RenderHost::Init()
//        2) 设备丢失（Present 检测到）→ 重建图形设备并重新挂载
//        3) 挂载失效（窗口没了/父窗口变了/DefView 没了）→ 重建全部壁纸窗口
//        4) 挂载仍有效 → EnsureZOrder() 检查并修复 z 序/WorkerW
//
//  ---------------------------------------------------------------------------
//  3. 挂载顺序（RebuildDesktop）与卸载顺序（TeardownDesktop）
//  ---------------------------------------------------------------------------
//    挂载：
//      DesktopLayer::Setup（探测桌面结构 + 创建宿主窗口并挂到 DefView 下方）
//        → RenderHost::BindAll（给每个窗口建交换链 + 演示 visual，Commit）
//        → 每个显示器：RenderHost::CreateOverlayVisual（叠加 visual）
//          → Player::Attach（按 DisplayTarget 挂载：WebView2 建控制器 / mpv 起进程）
//    卸载（反序）：
//      Player::DetachAll（关闭 WebView2 控制器 / 结束 mpv 进程）
//        → RenderHost::UnbindAll（释放 visual/交换链）
//        → DesktopLayer::Teardown（销毁宿主窗口）
//
//  ---------------------------------------------------------------------------
//  4. 壁纸包与播放器选择（Step 1）
//  ---------------------------------------------------------------------------
//    - 入口路径优先级：--wallpaper <path> / --wallpaper=<path> > LWP_WALLPAPER >
//      <exe目录>\assets\wallpapers\demo-video
//    - WallpaperPackage 读取 wallpaper.json 并校验；旧用法（单 HTML/视频/无清单目录）
//      自动推断为临时包。
//    - PlayerRegistry 按包 type 创建播放器：web → WebPlayer，video → VideoPlayer。
//    - 包缺失/校验失败/类型不支持/播放器启动失败：日志写明原因，回退演示动画。
//
//  ---------------------------------------------------------------------------
//  5. 宿主服务与协议 v2（Step 3）
//  ---------------------------------------------------------------------------
//    - SystemBus（host/system_bus）：时间/电源/显示/全屏/锁屏/远程桌面 → 自动暂停条件；
//      看门狗每 500ms Poll()；锁屏/解锁来自 WM_WTSSESSION_CHANGE；显示变化来自
//      WM_DISPLAYCHANGE；约 1Hz 或变化时把 SystemState 快照交给 Player::OnSystemState。
//    - PauseState（core/pause_state）：暂停原因位掩码（user/fullscreen/battery/locked/remote），
//      任一原因存在即暂停；App::ApplyPauseState 把聚合结果交给 Player::SetPaused
//      （WebPlayer→协议 state 事件并停发音频；VideoPlayer→mpv IPC）并让 InputRouter 停转发。
//    - AudioBus（host/audio_bus）：仅当壁纸包声明 system-audio 权限时启动独立采集线程
//      （WASAPI loopback → 128 段频谱 ≈30Hz）；16ms 渲染定时器 TakeFrame() 取新帧
//      交给 Player::OnAudioFrame（WebPlayer 校验权限/暂停/ready 后推 audio 事件）。
//    - PropertyStore（core/property_store）：属性定义 → 当前值 → %APPDATA%\LiveWallpaper\
//      settings.json；看门狗 PollExternalChanges() 检测手改文件并触发 properties 事件。
//
//  ---------------------------------------------------------------------------
//  6. 鼠标输入路由（Step 2）
//  ---------------------------------------------------------------------------
//    - InputRouter 在控制窗口上注册 RawInput 鼠标（RIDEV_INPUTSINK）→ WM_INPUT；
//    - 过滤：播放器存在且可交互（AcceptsInput）、未暂停、光标在桌面区域（根窗口
//      是 Progman/WorkerW）、不在桌面图标上（默认策略；LVM_HITTEST 跨进程判断）；
//    - 坐标换算为显示器局部物理像素后调用 Player::OnInput → WebPlayer 转成
//      WebView2 SendMouseInput；16ms 渲染定时器里 Tick() 冲刷被限速的移动；
//    - 重建（RebuildDesktop）时 SetMonitors 更新布局；Teardown/外部窗口销毁时
//      Reset 清空状态；退出时 Stop 注销 RawInput。
//
//  ---------------------------------------------------------------------------
//  7. 兜底（失败时不弄坏桌面）
//  ---------------------------------------------------------------------------
//    - 图形初始化失败：报错退出，不创建/触碰任何桌面窗口；
//    - DesktopLayer::Setup / RenderHost::BindAll 失败：各自完整回滚，看门狗重试；
//    - 播放器不可用、页面加载失败、mpv 启动失败/异常退出、视频缺失：
//      保留/恢复 RenderHost 的清屏色演示动画；
//    - 播放器内容生效：隐藏演示 visual 并跳过演示动画 Present，避免无谓占用；
//    - 退出：销毁宿主窗口、关闭播放器、释放 COM 图形资源，桌面恢复原样。
// ============================================================================

#include "core/app.h"

#include "common/log.h"
#include "common/text.h"
#include "core/pause_state.h"
#include "core/property_store.h"
#include "core/wallpaper_package.h"
#include "host/audio_bus.h"
#include "host/desktop_layer.h"
#include "host/input_router.h"
#include "host/render_host.h"
#include "host/system_bus.h"
#include "players/player.h"
#include "players/player_registry.h"

#include <wtsapi32.h>  // WTSRegisterSessionNotification / WM_WTSSESSION_CHANGE

#include <filesystem>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

namespace lwp::core {
namespace {

constexpr wchar_t kCtrlClassName[] = L"LWPController";          // 控制窗口类名
constexpr wchar_t kCtrlWindowTitle[] = L"LiveWallpaperController";  // 控制窗口标题（调试查找方便）

// 定时器 ID（同一个窗口的多个 WM_TIMER 用 wParam 区分）
constexpr UINT_PTR kTimerRender = 1;    // 16ms：演示动画渲染
constexpr UINT_PTR kTimerWatchdog = 2;  // 500ms：巡检/修复/重试

// 热键 ID（WM_HOTKEY 的 wParam）
constexpr UINT kHotkeyQuit = 1;         // Ctrl+Alt+Q 退出
constexpr UINT kHotkeyReattach = 2;     // Ctrl+Alt+R 强制重挂
constexpr UINT kHotkeyTogglePause = 3;  // Ctrl+Alt+P 暂停/恢复视频（验证 JS 事件协议）

constexpr UINT kRenderIntervalMs = 16;    // 约 60fps（+ Present 垂直同步节流）
constexpr UINT kWatchdogIntervalMs = 500; // 每 0.5 秒检查一次

// 宽路径转 UTF-8（只用于日志输出；中文路径在 UTF-8 日志文件里正常显示）
std::string PathToUtf8(const std::filesystem::path& path)
{
    const std::wstring wide = path.wstring();
    if (wide.empty())
    {
        return {};
    }
    const int size = WideCharToMultiByte(
        CP_UTF8, 0, wide.data(), static_cast<int>(wide.size()), nullptr, 0, nullptr, nullptr);
    if (size <= 0)
    {
        return {};
    }
    std::string out(static_cast<size_t>(size), '\0');
    WideCharToMultiByte(
        CP_UTF8, 0, wide.data(), static_cast<int>(wide.size()), out.data(), size, nullptr, nullptr);
    return out;
}

// 主服务对象：把挂载层、渲染宿主、播放器（WebView2 / mpv 等）串起来
class App
{
public:
    explicit App(HINSTANCE instance);
    ~App();

    App(const App&) = delete;
    App& operator=(const App&) = delete;

    int Run();

private:
    // 控制窗口过程（消息分发）
    static LRESULT CALLBACK CtrlProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam);

    bool RegisterCtrlClass();
    bool CreateCtrlWindow();
    void OnCtrlDestroy(HWND hwnd);
    void StartPlayer();

    bool RebuildDesktop();        // 卸载旧的 → 重新探测/挂载 → 绑定渲染与播放器
    void TeardownDesktop();       // 反序卸载：Player → RenderHost → DesktopLayer
    bool DesktopStillValid() const;
    void RecoverDesktop(std::string_view reason);  // 系统事件后的“检查并修复或重建”
    void OnHostWindowDestroyed(HWND hwnd);         // DesktopLayer 外部销毁回调

    void OnRenderTimer();         // 16ms
    void OnWatchdogTimer();       // 500ms
    void OnGraphicsLost();        // 图形设备丢失后的重建
    void LogGraphicsRetryFailure(HRESULT hr);  // 重试失败日志节流

    // Step 3 宿主服务回调/辅助
    void ApplyPauseState(std::string_view trigger);  // 把 PauseState 聚合结果应用到播放器/输入路由
    void OnSystemCondition(core::PauseReason reason, bool active);  // SystemBus 自动暂停条件变化
    void OnSystemState(const core::SystemState& state);             // SystemBus 状态快照（约 1Hz/变化）

    HINSTANCE instance_ = nullptr;   // 进程实例句柄
    HWND ctrl_ = nullptr;            // 隐藏的顶层控制窗口
    host::DesktopLayer layer_;       // 桌面挂载层（HWND 树）
    host::RenderHost renderer_;      // D3D11/DComp 渲染宿主（演示动画 + visual 树）
    std::unique_ptr<players::Player> player_;  // 当前壁纸播放器（Registry 按包类型创建；空=仅演示动画）
    host::InputRouter inputRouter_;  // 鼠标输入路由（RawInput → 过滤/换算 → Player::OnInput）

    // Step 3 宿主服务
    core::WallpaperPackage package_;  // 已加载的壁纸包（属性定义/权限；hasPackage_=true 有效）
    bool hasPackage_ = false;
    core::PauseState pauseState_;     // 暂停原因聚合（user/fullscreen/battery/locked/remote）
    host::SystemBus systemBus_;       // 系统状态总线（时间/电源/显示/全屏/锁屏/远程）
    host::AudioBus audioBus_;         // 系统音频频谱总线（WASAPI loopback，独立线程）
    core::PropertyStore propertyStore_;  // 壁纸属性值存储（settings.json）
    bool systemBusStarted_ = false;   // SystemBus 是否已启动
    bool audioEnabled_ = false;       // AudioBus 是否已启动（壁纸声明 system-audio 权限）
    bool lastAppliedPaused_ = false;  // 上次下发给播放器的聚合暂停状态（避免重复下发）
    std::string lastAppliedReasons_;  // 上次下发给播放器的暂停原因

    UINT taskbarCreatedMsg_ = 0;     // RegisterWindowMessage(L"TaskbarCreated") 的返回值
    bool sessionNotifyRegistered_ = false;  // WTS 会话通知是否注册成功
    bool graphicsReady_ = false;     // 图形设备当前是否可用
    bool graphicsRetryLogged_ = false;  // 图形设备重建失败只记一次日志
    bool attachFailLogged_ = false;  // “Shell 未就绪”类挂载失败只记一次日志
};

// 构造时给 DesktopLayer 注入“外部销毁回调”：Explorer 重启等情况下宿主窗口被系统销毁，
// DesktopLayer 会回调到这里，让我们及时释放 WebView2/DComp 资源。
// 注意：当前所有窗口消息都在主线程，回调期间不会有其他线程访问这些成员。
App::App(HINSTANCE instance)
    : instance_(instance),
      layer_(instance, [this](HWND hwnd) { OnHostWindowDestroyed(hwnd); })
{
}

App::~App()
{
    // 兜底清理；正常退出路径在 Run() 末尾已经清理过，这里重复调用是幂等的
    inputRouter_.Stop();
    systemBus_.Stop();
    audioBus_.Stop();
    TeardownDesktop();
    if (player_)
    {
        player_->Shutdown();
        player_.reset();
    }
    layer_.Shutdown();
    renderer_.Shutdown();
}

// 程序主流程（生命周期脚本）
int App::Run()
{
    log::Info("LiveWallpaper 启动");

    // ---- 第 1 步：图形设备（D3D11 + DXGI + DComp）----
    // 失败直接报错退出：此时还没有创建任何桌面窗口，不会弄坏桌面。
    const HRESULT initHr = renderer_.Init();
    if (FAILED(initHr))
    {
        log::Error("图形设备初始化失败：hr=0x{:08X}", static_cast<unsigned>(initHr));
        MessageBoxW(nullptr,
                    L"Direct3D / DirectComposition 初始化失败，壁纸未启动。\n详情请查看日志。",
                    L"LiveWallpaper", MB_OK | MB_ICONERROR);
        return 1;
    }
    graphicsReady_ = true;
    log::Info("图形设备初始化成功");

    // ---- 第 2 步：桌面挂载层（注册宿主窗口类）----
    if (!layer_.Initialize())
    {
        log::Error("桌面挂载层初始化失败");
        MessageBoxW(nullptr, L"桌面挂载层初始化失败，壁纸未启动。", L"LiveWallpaper",
                    MB_OK | MB_ICONERROR);
        renderer_.Shutdown();
        graphicsReady_ = false;
        return 1;
    }

    // ---- 第 3 步：壁纸包解析 + 按类型创建播放器（WebView2 环境异步创建 / mpv 等）----
    StartPlayer();

    // ---- 第 4 步：隐藏的控制窗口 ----
    if (!RegisterCtrlClass() || !CreateCtrlWindow())
    {
        log::Error("控制窗口初始化失败");
        TeardownDesktop();
        layer_.Shutdown();
        renderer_.Shutdown();
        graphicsReady_ = false;
        return 1;
    }

    // TaskbarCreated 是 Shell 注册的广播消息，必须在运行时取 ID（不是固定值）
    taskbarCreatedMsg_ = RegisterWindowMessageW(L"TaskbarCreated");

    // ---- 第 4b 步：鼠标输入路由（RawInput 鼠标 → WM_INPUT 投递到控制窗口）----
    // 失败不致命：壁纸照常显示，只是没有鼠标交互（InputRouter 内部已写日志）
    inputRouter_.Start(ctrl_);

    // ---- 第 4b-2 步：Step 4 权限模型 —— 仅当壁纸包声明 keyboard 权限时启用键盘捕获 ----
    // 默认关闭（不注册 RawInput 键盘设备）；启用后也只在桌面激活时转发，且不记录按键内容
    if (hasPackage_ && package_.HasPermission(L"keyboard"))
    {
        inputRouter_.SetKeyboardEnabled(true);
    }
    else
    {
        log::Info("键盘输入未启用（壁纸包未声明 keyboard 权限，默认拒绝）");
    }

    // ---- 第 4c 步：系统状态总线（自动暂停条件 + 协议 v2 system 数据源）----
    // 立即采集一次：初始成立的条件（如电池供电/全屏前台）会触发暂停；之后 500ms Poll 一次
    systemBus_.Start(
        [this](core::PauseReason reason, bool active) { OnSystemCondition(reason, active); },
        [this](const core::SystemState& state) { OnSystemState(state); });
    systemBusStarted_ = true;

    // ---- 第 4d 步：音频频谱总线（仅当壁纸包声明 system-audio 权限时启动）----
    if (hasPackage_ && package_.HasPermission(L"system-audio"))
    {
        audioEnabled_ = audioBus_.Start();
        if (!audioEnabled_)
        {
            log::Warn("AudioBus 启动失败，音频可视化不可用");
        }
    }
    else
    {
        log::Info("当前壁纸未声明 system-audio 权限，不启动系统音频采集");
    }

    // ---- 第 5 步：全局热键 ----
    // 本机可能被其他程序占用（RegisterHotKey 返回 1409），失败只记警告不致命
    if (!RegisterHotKey(ctrl_, kHotkeyQuit, MOD_CONTROL | MOD_ALT | MOD_NOREPEAT, 'Q'))
    {
        log::Warn("注册热键 Ctrl+Alt+Q 失败：GetLastError={}", GetLastError());
    }
    if (!RegisterHotKey(ctrl_, kHotkeyReattach, MOD_CONTROL | MOD_ALT | MOD_NOREPEAT, 'R'))
    {
        log::Warn("注册热键 Ctrl+Alt+R 失败：GetLastError={}", GetLastError());
    }
    if (!RegisterHotKey(ctrl_, kHotkeyTogglePause, MOD_CONTROL | MOD_ALT | MOD_NOREPEAT, 'P'))
    {
        log::Warn("注册热键 Ctrl+Alt+P 失败：GetLastError={}", GetLastError());
    }

    // ---- 第 6 步：会话通知（锁屏/解锁事件）----
    // 需要顶层窗口；失败只是拿不到解锁通知，看门狗仍会兜底
    sessionNotifyRegistered_ =
        WTSRegisterSessionNotification(ctrl_, NOTIFY_FOR_THIS_SESSION) != FALSE;
    if (!sessionNotifyRegistered_)
    {
        log::Warn("WTSRegisterSessionNotification 失败：GetLastError={}", GetLastError());
    }

    // ---- 第 7 步：两个定时器 ----
    SetTimer(ctrl_, kTimerRender, kRenderIntervalMs, nullptr);    // 16ms 渲染
    SetTimer(ctrl_, kTimerWatchdog, kWatchdogIntervalMs, nullptr); // 500ms 看门狗

    // ---- 第 8 步：首次挂载 + 启动自检 ----
    RebuildDesktop();
    if (DesktopStillValid())
    {
        log::Info("启动自检通过：壁纸挂载有效");
    }
    else
    {
        log::Info("启动自检：壁纸尚未挂载（Shell 可能未就绪），看门狗将持续重试");
    }

    // ---- 第 9 步：消息循环 ----
    // 所有窗口消息、热键、定时器、WebView2 异步回调都在这里被派发；
    // GetMessage 返回 0 表示收到 WM_QUIT（由控制窗口 WM_DESTROY 的 PostQuitMessage 发出）。
    MSG msg = {};
    while (GetMessageW(&msg, nullptr, 0, 0) > 0)
    {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }

    // ---- 第 10 步：退出清理（顺序很重要）----
    // 先停输入捕获/宿主服务线程 → 再断播放器（WebView2 控制器 / mpv 进程）→ 释放 DComp/交换链 →
    // 最后销毁宿主窗口，避免悬空引用
    log::Info("开始退出：卸载壁纸并释放图形资源");
    inputRouter_.Stop();
    systemBus_.Stop();
    audioBus_.Stop();
    TeardownDesktop();
    if (player_)
    {
        player_->Shutdown();
        player_.reset();
    }
    layer_.Shutdown();
    renderer_.Shutdown();
    graphicsReady_ = false;
    log::Info("应用退出");
    return 0;
}

// 解析壁纸包并创建对应播放器：
//   1) 覆盖路径：--wallpaper <文件/目录/wallpaper.json> 或环境变量 LWP_WALLPAPER
//   2) 默认路径：<exe目录>\assets\wallpapers\demo-video（含 wallpaper.json）
//   3) LoadWallpaperPackage 读取/校验清单，失败直接写日志并回退演示动画
//   4) PlayerRegistry 按 package.type 创建播放器（web → WebPlayer，video → VideoPlayer）
// 任何一步失败都不创建播放器，保留 RenderHost 的清屏色演示动画作为兜底。
void App::StartPlayer()
{
    package_ = core::WallpaperPackage{};
    hasPackage_ = false;

    const std::filesystem::path overridePath = core::GetWallpaperOverridePath();
    std::filesystem::path packageInput;
    const char* source = "默认壁纸包";
    if (!overridePath.empty())
    {
        packageInput = overridePath;
        source = "命令行/环境变量覆盖";
    }
    else
    {
        packageInput = core::DefaultWallpaperPackageDir();
        if (packageInput.empty())
        {
            log::Warn("无法确定默认壁纸包目录，使用演示动画兜底");
            return;
        }
    }

    core::WallpaperPackage package;
    std::string error;
    if (!core::LoadWallpaperPackage(packageInput, package, error))
    {
        log::Warn("壁纸包加载失败（{}）：{}，使用演示动画兜底", PathToUtf8(packageInput), error);
        return;
    }
    package_ = package;
    hasPackage_ = true;

    std::string permissionText = "无";
    if (!package.permissions.empty())
    {
        permissionText.clear();
        for (const std::wstring& permission : package.permissions)
        {
            if (!permissionText.empty())
            {
                permissionText.push_back(',');
            }
            permissionText += text::WideToUtf8(permission);
        }
    }
    log::Info("壁纸包已加载（{}）：id={} title={} type={} entry={} root={} permissions=[{}]", source,
              text::WideToUtf8(package.id), text::WideToUtf8(package.title),
              text::WideToUtf8(package.type), text::WideToUtf8(package.entry),
              PathToUtf8(package.root), permissionText);
    // Step 4 权限模型：授权来源固定为当前壁纸包的 wallpaper.json permissions；未声明即拒绝
    log::Info("权限模型（授权来源：{} 的 wallpaper.json permissions；未声明即默认拒绝）："
              "pointer={} keyboard={} microphone={} network={} system-audio={}",
              text::WideToUtf8(package.id), package.HasPermission(L"pointer"),
              package.HasPermission(L"keyboard"), package.HasPermission(L"microphone"),
              package.HasPermission(L"network"), package.HasPermission(L"system-audio"));

    std::unique_ptr<players::Player> player = players::PlayerRegistry::Create(package.type);
    if (!player)
    {
        log::Warn("不支持的壁纸类型 \"{}\"（包：{}），使用演示动画兜底",
                  text::WideToUtf8(package.type), text::WideToUtf8(package.id));
        return;
    }

    // Start 只做同步准备（WebPlayer 发起异步环境创建；VideoPlayer 查找 mpv/校验路径）
    if (!player->Start(package))
    {
        log::Warn("{} 播放器启动失败（包：{}），使用演示动画兜底",
                  text::WideToUtf8(package.type), text::WideToUtf8(package.id));
        return;
    }

    log::Info("{} 播放器启动中（包：{}，入口：{}）", text::WideToUtf8(package.type),
              text::WideToUtf8(package.id), text::WideToUtf8(package.entry));
    player_ = std::move(player);
    // 播放器创建后立即交给输入路由（Start 会在控制窗口创建后单独注册 RawInput）
    inputRouter_.SetPlayer(player_.get());

    // 初始化属性存储（壁纸包 properties 定义 → 当前值 → %APPDATA%\LiveWallpaper\settings.json），
    // 并把初始属性值交给播放器；页面 ready 时 WebPlayer 会自动补发 properties 事件。
    std::string propertyError;
    propertyStore_.Initialize(package_.id, package_.properties, &propertyError);
    if (!propertyError.empty())
    {
        log::Warn("PropertyStore：{}", propertyError);
    }
    if (propertyStore_.HasDefinitions())
    {
        log::Info("壁纸属性已加载：{} 项（{}），持久化文件：{}",
                  propertyStore_.Values().size(),
                  core::PropertyStore::DescribeValues(propertyStore_.Values()),
                  PathToUtf8(propertyStore_.SettingsPath()));
        player_->OnPropertiesChanged(propertyStore_.Values());
    }
}

// 把 PauseState 聚合结果应用到播放器与输入路由（原因变化但暂停状态不变时也同步 reasons）。
// 统一入口：手动热键、全屏/电池/锁屏/远程桌面条件变化都走这里。
void App::ApplyPauseState(std::string_view trigger)
{
    const bool paused = pauseState_.IsPaused();
    const std::string reasons = pauseState_.ReasonsString();
    if (paused == lastAppliedPaused_ && reasons == lastAppliedReasons_)
    {
        return;
    }
    lastAppliedPaused_ = paused;
    lastAppliedReasons_ = reasons;
    log::Info("暂停状态聚合（{}）：paused={} reasons=[{}]", trigger, paused, reasons);
    if (player_)
    {
        // Player 保存暂停状态并同步内容：
        //   WebPlayer → 协议 v2 state 事件（reasons 数组；暂停期间停发 audio 频谱）
        //   VideoPlayer → 通过 IPC 暂停/恢复 mpv
        player_->SetPaused(paused, reasons);
    }
    // 暂停后立即 Tick：InputRouter 不必等下一次鼠标事件就补发 LEAVE 并停止转发；恢复后不额外动作
    inputRouter_.Tick();
}

// SystemBus 自动暂停条件变化：更新 PauseState 并重新应用聚合结果
void App::OnSystemCondition(core::PauseReason reason, bool active)
{
    log::Info("系统暂停条件：{} {}", core::PauseState::ReasonName(reason),
              active ? "生效" : "解除");
    pauseState_.SetReason(reason, active);
    ApplyPauseState("system");
}

// SystemBus 状态快照（约 1Hz 或变化时）→ 交给播放器（WebPlayer 推 system 事件）
void App::OnSystemState(const core::SystemState& state)
{
    if (player_)
    {
        player_->OnSystemState(state);
    }
}

bool App::RegisterCtrlClass()
{
    WNDCLASSEXW wc = {};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = CtrlProc;
    wc.hInstance = instance_;
    wc.lpszClassName = kCtrlClassName;
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    if (!RegisterClassExW(&wc))
    {
        const DWORD err = GetLastError();
        if (err != ERROR_CLASS_ALREADY_EXISTS)
        {
            log::Error("注册控制窗口类失败：GetLastError={}", err);
            return false;
        }
    }
    return true;
}

bool App::CreateCtrlWindow()
{
    // 控制窗口必须是隐藏的**顶层窗口**：
    //   1) TaskbarCreated 广播只发给顶层窗口，HWND_MESSAGE 消息窗口收不到；
    //   2) 热键/会话通知也要求普通顶层窗口。
    // WS_OVERLAPPED 不带 WS_VISIBLE → 窗口不可见；WS_EX_TOOLWINDOW → 不出现在任务栏/Alt-Tab。
    // 通过 lpParam 把 this 传进去，CtrlProc 在 WM_NCCREATE 里存到 GWLP_USERDATA。
    ctrl_ = CreateWindowExW(
        WS_EX_TOOLWINDOW,
        kCtrlClassName, kCtrlWindowTitle,
        WS_OVERLAPPED,  // 不带 WS_VISIBLE，所以不会显示
        0, 0, 0, 0,
        nullptr, nullptr, instance_, this);
    if (!ctrl_)
    {
        log::Error("创建控制窗口失败：GetLastError={}", GetLastError());
        return false;
    }
    return true;
}

// 控制窗口 WM_DESTROY：注销会话通知、清空指针、投递 WM_QUIT 结束消息循环
void App::OnCtrlDestroy(HWND hwnd)
{
    if (sessionNotifyRegistered_)
    {
        WTSUnRegisterSessionNotification(hwnd);
        sessionNotifyRegistered_ = false;
    }
    if (ctrl_ == hwnd)
    {
        ctrl_ = nullptr;
    }
    PostQuitMessage(0);  // 让 Run() 里的 GetMessageW 返回 0
}

bool App::DesktopStillValid() const
{
    // 图形设备 + 桌面挂载两者都有效才算健康；播放器状态不参与判定（失败只回退演示动画）
    return graphicsReady_ && layer_.StillValid();
}

// 卸载当前所有壁纸窗口与绑定资源（重建前的第一步，或退出清理）。
// 顺序：先清空输入路由状态，再卸载播放器内容（断开 visual / 结束 mpv），
// 再释放 DComp/交换链，最后销毁宿主窗口。
void App::TeardownDesktop()
{
    inputRouter_.Reset();  // 清空“正在转发”状态与暂存移动（页面随后卸载，不发 LEAVE）
    if (player_)
    {
        player_->DetachAll();
    }
    renderer_.UnbindAll();
    layer_.Teardown();
}

// 一次完整挂载：卸载旧资源 → 枚举显示器 → 挂宿主窗口 → 建渲染资源 → 挂 WebView2。
// 任何一步失败都回滚，不留下半挂载状态；返回 false 时由看门狗在下一轮重试。
bool App::RebuildDesktop()
{
    TeardownDesktop();
    if (!graphicsReady_)
    {
        return false;
    }

    // 1) 枚举所有显示器（物理像素矩形）
    std::vector<RECT> monitors;
    if (!host::EnumerateMonitors(monitors))
    {
        if (!attachFailLogged_)
        {
            log::Warn("枚举显示器失败，看门狗将持续重试");
            attachFailLogged_ = true;
        }
        return false;
    }

    // 2) 桌面挂载层：探测 Shell 结构 + 给每个显示器创建并挂载宿主窗口
    //    失败常见于 Explorer 重启期间 Shell 还没建好 Progman/DefView
    if (!layer_.Setup(monitors))
    {
        if (!attachFailLogged_)
        {
            log::Warn("桌面挂载失败（Shell 可能尚未就绪），看门狗将持续重试");
            attachFailLogged_ = true;  // 节流：连续失败只记一次
        }
        return false;
    }

    // 3) 渲染宿主：为每个宿主窗口创建组合交换链 + 演示 visual
    if (!renderer_.BindAll(layer_.Windows(), monitors))
    {
        log::Error("渲染资源绑定失败，回滚本次挂载");
        renderer_.UnbindAll();
        layer_.Teardown();
        return false;
    }

    attachFailLogged_ = false;
    log::Info("壁纸已挂载：{} 台显示器，结构={}", monitors.size(),
              layer_.IsRaised() ? "raised(24H2+)" : "classic(WorkerW)");
    for (size_t i = 0; i < monitors.size(); ++i)
    {
        const RECT& r = monitors[i];
        log::Info("  显示器 {}：{}x{} @ ({},{})", i, r.right - r.left, r.bottom - r.top,
                  r.left, r.top);
    }

    // 输入路由的显示器布局与本次挂载保持一致（下标 = DisplayIndex；重建后自动恢复转发）
    inputRouter_.SetMonitors(monitors);

    // 4) 把播放器内容挂到每台显示器上（WebView2 挂 overlay visual；mpv 起子进程嵌宿主窗口）。
    //    Attach 失败不致命：底层演示动画仍然可用，App 的 OnRenderTimer 会继续兜底。
    if (player_)
    {
        for (size_t i = 0; i < monitors.size(); ++i)
        {
            IDCompositionVisual* overlay = renderer_.CreateOverlayVisual(i);
            if (!overlay)
            {
                // WebPlayer 需要 overlay；VideoPlayer 忽略它。为空时照样 Attach，由播放器自己判断
                log::Warn("创建叠加 visual 失败：显示器 {}（WebView2 类型将保持演示动画）", i);
            }
            players::DisplayTarget target;
            target.displayIndex = i;
            target.hwnd = layer_.Windows()[i];
            target.monitorRect = monitors[i];
            target.overlayVisual = overlay;
            target.dcomp = renderer_.DCompDevice();
            player_->Attach(target);
        }
    }
    return true;
}

// 系统事件（Explorer 重启广播、解锁、唤醒等）后的统一恢复入口：
// 挂载仍有效就只检查 z 序，失效才完整重建。
void App::RecoverDesktop(std::string_view reason)
{
    if (!DesktopStillValid())
    {
        log::Warn("{}：壁纸挂载已失效，开始重建", reason);
        RebuildDesktop();
        return;
    }
    layer_.EnsureZOrder();
    log::Info("{}：壁纸挂载仍然有效", reason);
}

// DesktopLayer 回调：宿主窗口被外部销毁（典型是 Explorer 重启导致 Progman 整棵子树销毁）。
// 立即卸载播放器内容（关闭 WebView2 控制器 / 结束 mpv 子进程，否则它绑定的 overlay visual
// 或子窗口会悬空）并释放该窗口的渲染槽位；随后看门狗检测到 DesktopStillValid()==false，
// 会调用 RebuildDesktop() 完整重建。
void App::OnHostWindowDestroyed(HWND hwnd)
{
    log::Warn("宿主窗口被外部销毁（hwnd=0x{:X}），释放其渲染资源",
              reinterpret_cast<uintptr_t>(hwnd));
    inputRouter_.Reset();  // 停止转发并清空状态，重建成功后自动恢复
    if (player_)
    {
        player_->DetachAll();
    }
    renderer_.UnbindWindow(hwnd);
}

// 16ms 渲染定时器回调：播放器内容尚未生效时画底层演示动画。
// 播放器内容生效后隐藏演示 visual 并跳过 Present（省电）：
//   - WebPlayer：overlay visual 盖住屏幕；
//   - VideoPlayer：mpv 子窗口在宿主窗口内部，需要清空根 visual 的演示内容才能露出。
// 播放器内容失效（页面加载失败 / mpv 退出或播放错误）时恢复演示 visual 并继续画兜底动画。
void App::OnRenderTimer()
{
    // 输入路由节拍（每 16ms）：冲刷被限速暂存的鼠标移动、暂停时补发 LEAVE
    inputRouter_.Tick();

    // 音频频谱：采集线程约 30Hz 发布新帧，这里取走并交给播放器（WebPlayer 按权限/暂停/ready 投递）
    if (audioEnabled_ && player_)
    {
        core::AudioFrame frame;
        if (audioBus_.TakeFrame(frame))
        {
            player_->OnAudioFrame(frame);
        }
    }

    const bool contentActive = player_ && player_->HasActiveContent();
    if (contentActive)
    {
        if (renderer_.DemoContentEnabled())
        {
            renderer_.SetDemoContentEnabled(false);
            log::Info("播放器内容已生效，隐藏演示动画 visual 并停止兜底渲染");
        }
        return;
    }
    if (!renderer_.DemoContentEnabled())
    {
        renderer_.SetDemoContentEnabled(true);
        log::Info("播放器内容不可用，恢复演示动画兜底");
    }
    renderer_.RenderFrame();
}

void App::LogGraphicsRetryFailure(HRESULT hr)
{
    // 图形重建可能每次看门狗都失败（如 GPU 被禁用）；只记第一次，避免日志刷屏
    if (!graphicsRetryLogged_)
    {
        log::Error("图形设备重建失败：hr=0x{:08X}，看门狗将持续重试",
                   static_cast<unsigned>(hr));
        graphicsRetryLogged_ = true;
    }
}

// 设备丢失（驱动更新/GPU 重置/Present 返回 DEVICE_REMOVED）后的重建流程：
// 拆除桌面挂载 → 重建 D3D11/DComp 设备 → 重新挂载（含 WebView2 重绑）。
void App::OnGraphicsLost()
{
    log::Warn("检测到图形设备丢失，释放并重建图形设备");
    TeardownDesktop();
    renderer_.Shutdown();
    graphicsReady_ = false;

    const HRESULT hr = renderer_.Init();
    if (FAILED(hr))
    {
        LogGraphicsRetryFailure(hr);  // 失败时 graphicsReady_ 仍为 false，看门狗会继续重试
        return;
    }
    graphicsReady_ = true;
    graphicsRetryLogged_ = false;
    log::Info("图形设备重建成功");
    RebuildDesktop();
}

// 500ms 看门狗：程序的“自愈”核心。
// 四件事按顺序判断：图形没就绪重试 → 设备丢失重建 → 挂载失效重建 → 否则检查 z 序。
void App::OnWatchdogTimer()
{
    // 0) Step 3 宿主服务：
    //    - SystemBus::Poll（500ms）：刷新电源/远程/全屏/时间；条件变化→PauseState；秒变化/变化→system 快照
    //    - PropertyStore::PollExternalChanges：检测 settings.json 被外部手改并重新加载
    if (systemBusStarted_)
    {
        systemBus_.Poll();
    }
    if (propertyStore_.HasDefinitions() && propertyStore_.PollExternalChanges())
    {
        log::Info("属性值已由 settings.json 外部修改更新：{}",
                  core::PropertyStore::DescribeValues(propertyStore_.Values()));
        if (player_)
        {
            player_->OnPropertiesChanged(propertyStore_.Values());
        }
    }

    // 1) 图形设备尚未就绪（例如上次 OnGraphicsLost 重建失败）：每次看门狗重试 Init
    if (!graphicsReady_)
    {
        const HRESULT hr = renderer_.Init();
        if (FAILED(hr))
        {
            LogGraphicsRetryFailure(hr);
            return;
        }
        graphicsReady_ = true;
        graphicsRetryLogged_ = false;
        log::Info("图形设备重建成功");
        RebuildDesktop();
        return;
    }

    // 2) Present 检测到设备丢失/重置
    if (renderer_.DeviceLost())
    {
        OnGraphicsLost();
        return;
    }

    // 3) 挂载失效（Explorer 重启、Shell 换结构、宿主窗口丢失等）→ 完整重建
    if (!DesktopStillValid())
    {
        RebuildDesktop();
        return;
    }

    // 4) 挂载仍有效，但 Shell 可能重建了 WorkerW 或打乱 z 序 → 只在顺序不对时才动窗口
    layer_.EnsureZOrder();
}

// 控制窗口的消息处理中心。
// 所有入口都在 UI 线程：WM_NCCREATE 先存 this 指针，之后通过 GWLP_USERDATA 取回 App*。
LRESULT CALLBACK App::CtrlProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam)
{
    if (msg == WM_NCCREATE)
    {
        auto* cs = reinterpret_cast<CREATESTRUCTW*>(lParam);
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(cs->lpCreateParams));
        return DefWindowProcW(hwnd, msg, wParam, lParam);
    }

    auto* app = reinterpret_cast<App*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    if (!app)
    {
        return DefWindowProcW(hwnd, msg, wParam, lParam);
    }

    // Explorer 重启后会广播 TaskbarCreated（消息 ID 由 RegisterWindowMessage 动态分配，
    // 所以必须在 switch 之前用保存的 taskbarCreatedMsg_ 比较）。
    if (app->taskbarCreatedMsg_ != 0 && msg == app->taskbarCreatedMsg_)
    {
        log::Info("收到 TaskbarCreated（资源管理器重启）");
        app->RecoverDesktop("资源管理器重启");
        return 0;
    }

    switch (msg)
    {
    case WM_HOTKEY:
        if (wParam == kHotkeyQuit)
        {
            log::Info("收到退出热键 Ctrl+Alt+Q");
            DestroyWindow(hwnd);  // → WM_DESTROY → PostQuitMessage → 消息循环退出
        }
        else if (wParam == kHotkeyReattach)
        {
            log::Info("收到重挂热键 Ctrl+Alt+R");
            app->RebuildDesktop();  // 手动测试重建/恢复逻辑
        }
        else if (wParam == kHotkeyTogglePause)
        {
            // 暂停/恢复（用户原因）：与全屏/电池/锁屏等自动原因统一聚合到 PauseState
            if (!app->player_)
            {
                log::Warn("收到暂停/恢复热键 Ctrl+Alt+P，但当前没有启用的播放器");
                return 0;
            }
            const bool userPaused = !app->pauseState_.Has(core::PauseReason::User);
            app->pauseState_.SetReason(core::PauseReason::User, userPaused);
            log::Info("收到暂停/恢复热键 Ctrl+Alt+P → 用户暂停={}（聚合暂停={}，原因=[{}]）",
                      userPaused, app->pauseState_.IsPaused(), app->pauseState_.ReasonsString());
            app->ApplyPauseState("hotkey");
        }
        return 0;

    case WM_TIMER:
        if (wParam == kTimerRender)
        {
            app->OnRenderTimer();    // 16ms：演示动画
        }
        else if (wParam == kTimerWatchdog)
        {
            app->OnWatchdogTimer();  // 500ms：巡检/自愈
        }
        return 0;

    case WM_INPUT:
        // RawInput 鼠标事件（Step 2）：交给 InputRouter 过滤/坐标换算/转发给播放器；
        // 处理完必须交给 DefWindowProc，让系统完成 RawInput 缓冲区清理。
        app->inputRouter_.OnRawInput(reinterpret_cast<HRAWINPUT>(lParam));
        return DefWindowProcW(hwnd, msg, wParam, lParam);

    case WM_DISPLAYCHANGE:
        // 分辨率/显示器拓扑变化：显示器矩形可能变了，直接按新布局重建
        log::Info("显示设置变化：{}x{}，重建壁纸", LOWORD(lParam), HIWORD(lParam));
        app->RebuildDesktop();
        app->systemBus_.OnDisplayChanged();  // 刷新显示/DPI 信息并推送 system 快照
        return 0;

    case WM_POWERBROADCAST:
        // 电源状态变化（插拔电源/电池电量）：立即刷新电源信息（自动暂停条件）
        if (wParam == PBT_APMPOWERSTATUSCHANGE)
        {
            log::Info("电源状态变化");
            app->systemBus_.Poll();
            return TRUE;
        }
        // 睡眠/休眠恢复：设备、Shell 结构都可能变化，走统一恢复入口检查
        if (wParam == PBT_APMRESUMEAUTOMATIC || wParam == PBT_APMRESUMESUSPEND)
        {
            log::Info("系统从睡眠/休眠恢复");
            app->systemBus_.Poll();
            app->RecoverDesktop("系统唤醒");
        }
        return TRUE;  // 文档要求处理了电源广播返回 TRUE

    case WM_WTSSESSION_CHANGE:
        // 会话锁定/解锁/控制台连接（来自 WTSRegisterSessionNotification）
        if (wParam == WTS_SESSION_LOCK)
        {
            log::Info("会话已锁定");
            app->systemBus_.SetSessionLocked(true);  // 自动暂停原因 locked
        }
        else if (wParam == WTS_SESSION_UNLOCK)
        {
            log::Info("会话已解锁");
            app->systemBus_.SetSessionLocked(false);  // 解除 locked 原因
            app->RecoverDesktop("会话解锁");
        }
        else if (wParam == WTS_CONSOLE_CONNECT)
        {
            log::Info("控制台会话已连接");
            app->RecoverDesktop("控制台连接");
        }
        return 0;

    case WM_CLOSE:
        DestroyWindow(hwnd);  // 外部关闭控制窗口时也走正常退出流程
        return 0;

    case WM_DESTROY:
        app->OnCtrlDestroy(hwnd);  // 注销会话通知 + PostQuitMessage
        return 0;
    }
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

}  // namespace

int RunApp(HINSTANCE instance)
{
    App app(instance);
    return app.Run();
}

}  // namespace lwp::core
