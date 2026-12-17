#include "core/app.h"

#include "common/log.h"
#include "host/desktop_layer.h"
#include "host/render_host.h"
#include "players/web/web_player.h"

#include <wtsapi32.h>

#include <filesystem>
#include <string_view>
#include <vector>

namespace lwp::core {
namespace {

constexpr wchar_t kCtrlClassName[] = L"LWPController";
constexpr wchar_t kCtrlWindowTitle[] = L"LiveWallpaperController";

constexpr UINT_PTR kTimerRender = 1;
constexpr UINT_PTR kTimerWatchdog = 2;
constexpr UINT kHotkeyQuit = 1;
constexpr UINT kHotkeyReattach = 2;

constexpr UINT kRenderIntervalMs = 16;
constexpr UINT kWatchdogIntervalMs = 500;

class App
{
public:
    explicit App(HINSTANCE instance);
    ~App();

    App(const App&) = delete;
    App& operator=(const App&) = delete;

    int Run();

private:
    static LRESULT CALLBACK CtrlProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam);

    bool RegisterCtrlClass();
    bool CreateCtrlWindow();
    void OnCtrlDestroy(HWND hwnd);
    void StartWebPlayer();

    bool RebuildDesktop();
    void TeardownDesktop();
    bool DesktopStillValid() const;
    void RecoverDesktop(std::string_view reason);
    void OnHostWindowDestroyed(HWND hwnd);

    void OnRenderTimer();
    void OnWatchdogTimer();
    void OnGraphicsLost();
    void LogGraphicsRetryFailure(HRESULT hr);

    HINSTANCE instance_ = nullptr;
    HWND ctrl_ = nullptr;
    host::DesktopLayer layer_;
    host::RenderHost renderer_;
    players::WebPlayer webPlayer_;
    UINT taskbarCreatedMsg_ = 0;
    bool sessionNotifyRegistered_ = false;
    bool graphicsReady_ = false;
    bool graphicsRetryLogged_ = false;
    bool attachFailLogged_ = false;
    bool webPlayerEnabled_ = false;
};

App::App(HINSTANCE instance)
    : instance_(instance),
      layer_(instance, [this](HWND hwnd) { OnHostWindowDestroyed(hwnd); })
{
}

App::~App()
{
    // 兜底清理；正常退出路径在 Run() 末尾已经清理过，这里重复调用是幂等的
    TeardownDesktop();
    webPlayer_.Shutdown();
    layer_.Shutdown();
    renderer_.Shutdown();
}

int App::Run()
{
    log::Info("LiveWallpaper 启动");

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

    if (!layer_.Initialize())
    {
        log::Error("桌面挂载层初始化失败");
        MessageBoxW(nullptr, L"桌面挂载层初始化失败，壁纸未启动。", L"LiveWallpaper",
                    MB_OK | MB_ICONERROR);
        renderer_.Shutdown();
        graphicsReady_ = false;
        return 1;
    }

    StartWebPlayer();

    if (!RegisterCtrlClass() || !CreateCtrlWindow())
    {
        log::Error("控制窗口初始化失败");
        TeardownDesktop();
        layer_.Shutdown();
        renderer_.Shutdown();
        graphicsReady_ = false;
        return 1;
    }

    taskbarCreatedMsg_ = RegisterWindowMessageW(L"TaskbarCreated");

    if (!RegisterHotKey(ctrl_, kHotkeyQuit, MOD_CONTROL | MOD_ALT | MOD_NOREPEAT, 'Q'))
    {
        log::Warn("注册热键 Ctrl+Alt+Q 失败：GetLastError={}", GetLastError());
    }
    if (!RegisterHotKey(ctrl_, kHotkeyReattach, MOD_CONTROL | MOD_ALT | MOD_NOREPEAT, 'R'))
    {
        log::Warn("注册热键 Ctrl+Alt+R 失败：GetLastError={}", GetLastError());
    }

    sessionNotifyRegistered_ =
        WTSRegisterSessionNotification(ctrl_, NOTIFY_FOR_THIS_SESSION) != FALSE;
    if (!sessionNotifyRegistered_)
    {
        log::Warn("WTSRegisterSessionNotification 失败：GetLastError={}", GetLastError());
    }

    SetTimer(ctrl_, kTimerRender, kRenderIntervalMs, nullptr);
    SetTimer(ctrl_, kTimerWatchdog, kWatchdogIntervalMs, nullptr);

    RebuildDesktop();
    if (DesktopStillValid())
    {
        log::Info("启动自检通过：壁纸挂载有效");
    }
    else
    {
        log::Info("启动自检：壁纸尚未挂载（Shell 可能未就绪），看门狗将持续重试");
    }

    MSG msg = {};
    while (GetMessageW(&msg, nullptr, 0, 0) > 0)
    {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }

    log::Info("开始退出：卸载壁纸并释放图形资源");
    TeardownDesktop();
    webPlayer_.Shutdown();
    layer_.Shutdown();
    renderer_.Shutdown();
    graphicsReady_ = false;
    log::Info("应用退出");
    return 0;
}

void App::StartWebPlayer()
{
    wchar_t modulePath[MAX_PATH];
    const DWORD n = GetModuleFileNameW(nullptr, modulePath, MAX_PATH);
    if (n == 0 || n >= MAX_PATH)
    {
        log::Warn("获取程序路径失败，跳过 WebView2 视频壁纸");
        return;
    }

    const std::filesystem::path dir =
        std::filesystem::path(modulePath).parent_path() / L"assets" / L"wallpapers" / L"demo-video";
    std::error_code ec;
    const bool hasHtml = std::filesystem::exists(dir / L"index.html", ec);
    ec.clear();
    const bool hasVideo = std::filesystem::exists(dir / L"video.mp4", ec);
    if (!hasHtml || !hasVideo)
    {
        log::Warn("未找到视频壁纸资源（assets/wallpapers/demo-video/index.html 或 video.mp4），使用演示动画兜底");
        return;
    }

    if (webPlayer_.Start(dir.wstring()))
    {
        webPlayerEnabled_ = true;
        log::Info("WebView2 视频播放器启动中（同进程 composition hosting）");
    }
    else
    {
        log::Warn("WebView2 视频播放器启动失败，使用演示动画兜底");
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
    // 控制窗口必须是隐藏的顶层窗口：HWND_MESSAGE 消息窗口收不到 TaskbarCreated 广播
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
    PostQuitMessage(0);
}

bool App::DesktopStillValid() const
{
    return graphicsReady_ && layer_.StillValid();
}

void App::TeardownDesktop()
{
    webPlayer_.DetachAll();
    renderer_.UnbindAll();
    layer_.Teardown();
}

bool App::RebuildDesktop()
{
    TeardownDesktop();
    if (!graphicsReady_)
    {
        return false;
    }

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

    if (!layer_.Setup(monitors))
    {
        if (!attachFailLogged_)
        {
            log::Warn("桌面挂载失败（Shell 可能尚未就绪），看门狗将持续重试");
            attachFailLogged_ = true;
        }
        return false;
    }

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

    // 在演示画面之上挂载 WebView2 视频壁纸（失败时保留演示动画兜底）
    if (webPlayerEnabled_)
    {
        for (size_t i = 0; i < monitors.size(); ++i)
        {
            IDCompositionVisual* overlay = renderer_.CreateOverlayVisual(i);
            if (!overlay)
            {
                log::Warn("创建 WebView2 叠加 visual 失败：显示器 {}，保持演示动画", i);
                continue;
            }
            webPlayer_.Attach(i, layer_.Windows()[i], monitors[i], overlay,
                              renderer_.DCompDevice());
        }
    }
    return true;
}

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

void App::OnHostWindowDestroyed(HWND hwnd)
{
    log::Warn("宿主窗口被外部销毁（hwnd=0x{:X}），释放其渲染资源",
              reinterpret_cast<uintptr_t>(hwnd));
    webPlayer_.DetachAll();
    renderer_.UnbindWindow(hwnd);
}

void App::OnRenderTimer()
{
    // 视频页面已成功加载并覆盖显示时，不再 Present 底层演示动画，降低空闲占用
    if (webPlayer_.HasActiveContent())
    {
        return;
    }
    renderer_.RenderFrame();
}

void App::LogGraphicsRetryFailure(HRESULT hr)
{
    if (!graphicsRetryLogged_)
    {
        log::Error("图形设备重建失败：hr=0x{:08X}，看门狗将持续重试",
                   static_cast<unsigned>(hr));
        graphicsRetryLogged_ = true;
    }
}

void App::OnGraphicsLost()
{
    log::Warn("检测到图形设备丢失，释放并重建图形设备");
    TeardownDesktop();
    renderer_.Shutdown();
    graphicsReady_ = false;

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
}

void App::OnWatchdogTimer()
{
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

    if (renderer_.DeviceLost())
    {
        OnGraphicsLost();
        return;
    }

    if (!DesktopStillValid())
    {
        RebuildDesktop();
        return;
    }

    // 没失效也检查一下 z 序（换壁纸 / 幻灯片 / 虚拟桌面切换后 Shell 可能重建 WorkerW）
    layer_.EnsureZOrder();
}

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

    // Explorer 重启后会广播 TaskbarCreated：Shell 的窗口全部换新，检查并重建壁纸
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
            DestroyWindow(hwnd);
        }
        else if (wParam == kHotkeyReattach)
        {
            log::Info("收到重挂热键 Ctrl+Alt+R");
            app->RebuildDesktop();
        }
        return 0;

    case WM_TIMER:
        if (wParam == kTimerRender)
        {
            app->OnRenderTimer();
        }
        else if (wParam == kTimerWatchdog)
        {
            app->OnWatchdogTimer();
        }
        return 0;

    case WM_DISPLAYCHANGE:
        log::Info("显示设置变化：{}x{}，重建壁纸", LOWORD(lParam), HIWORD(lParam));
        app->RebuildDesktop();
        return 0;

    case WM_POWERBROADCAST:
        if (wParam == PBT_APMRESUMEAUTOMATIC || wParam == PBT_APMRESUMESUSPEND)
        {
            log::Info("系统从睡眠/休眠恢复");
            app->RecoverDesktop("系统唤醒");
        }
        return TRUE;

    case WM_WTSSESSION_CHANGE:
        if (wParam == WTS_SESSION_LOCK)
        {
            log::Info("会话已锁定");
        }
        else if (wParam == WTS_SESSION_UNLOCK)
        {
            log::Info("会话已解锁");
            app->RecoverDesktop("会话解锁");
        }
        else if (wParam == WTS_CONSOLE_CONNECT)
        {
            log::Info("控制台会话已连接");
            app->RecoverDesktop("控制台连接");
        }
        return 0;

    case WM_CLOSE:
        DestroyWindow(hwnd);
        return 0;

    case WM_DESTROY:
        app->OnCtrlDestroy(hwnd);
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
