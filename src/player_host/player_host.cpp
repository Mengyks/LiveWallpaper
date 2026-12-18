// ============================================================================
//  player_host 实现 —— 播放器子进程（LiveWallpaper.exe --player-host）
//
//  线程模型：
//    - 主线程（STA）：隐藏控制窗口 + 消息循环；创建渲染子窗口；驱动播放器
//      （WebView2 组合托管/异步回调都要求在同一 UI 线程）。
//    - IPC 读取线程：PeekNamedPipe 轮询 stdin，JSON 行放入队列并 PostMessage
//      到控制窗口，由主线程顺序处理（与核心命令顺序一致）。
//    - 播放器内部线程（VideoPlayer 的 mpv 管道线程等）由播放器自身管理。
//
//  渲染窗口：
//    attach 命令给出核心的宿主窗口 HWND（DesktopLayer 挂载到 Progman/WorkerW 的
//    WS_CHILD 窗口）。本进程在该宿主窗口内创建子窗口（WS_CHILD），对 web 类型
//    用本进程自己的 D3D11/DComp 设备为子窗口建立 target/visual 并交给 WebPlayer
//    做 composition hosting；video/gif 类型让 mpv --wid 嵌入该子窗口。
//    宿主窗口被销毁（Explorer 重启/核心重建）时子窗口随之销毁，本进程卸载所有
//    显示器内容，等待核心重新 attach；核心的演示动画继续兜底。
// ============================================================================

#include "player_host/player_host.h"

#include "common/json.h"
#include "common/log.h"
#include "common/text.h"
#include "core/host_state.h"
#include "core/wallpaper_package.h"
#include "players/player.h"
#include "players/player_ipc.h"
#include "players/player_registry.h"

#include <d3d11.h>
#include <dcomp.h>
#include <dxgi1_2.h>
#include <wrl/client.h>

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <deque>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

namespace lwp::player_host {
namespace {

constexpr wchar_t kCtrlClassName[] = L"LWPPlayerHostController";
constexpr wchar_t kDisplayClassName[] = L"LWPPlayerHostDisplay";
constexpr wchar_t kCtrlWindowTitle[] = L"LiveWallpaperPlayerHost";

constexpr UINT kMsgIpcLine = WM_APP + 10;          // 队列中有新的 IPC 命令行
constexpr UINT kMsgIpcClosed = WM_APP + 11;        // 核心 stdin 关闭（核心退出）
constexpr UINT kMsgWindowDestroyed = WM_APP + 12;  // 显示窗口被外部销毁（lParam=HWND）
constexpr UINT_PTR kTimerActivePoll = 1;           // 30ms：轮询播放器 active 状态
constexpr UINT kActivePollIntervalMs = 30;

// ---- 子进程 stdout 事件输出（线程安全；日志旁路接收器与 IPC 事件共用）----
std::mutex g_stdoutMutex;
HANDLE g_stdout = nullptr;

void WriteStdoutLine(const std::string& line)
{
    if (!g_stdout || g_stdout == INVALID_HANDLE_VALUE)
    {
        return;
    }
    std::string out = line;
    out.push_back('\n');
    std::lock_guard<std::mutex> lock(g_stdoutMutex);
    DWORD written = 0;
    WriteFile(g_stdout, out.data(), static_cast<DWORD>(out.size()), &written, nullptr);
}

void SendEvent(const json::Value& doc)
{
    WriteStdoutLine(json::Serialize(doc));
}

void SendSimpleEvent(const char* type)
{
    json::Value doc = json::Value::MakeObject({});
    doc.Set("type", json::Value::MakeString(type));
    SendEvent(doc);
}

void SendStartFailed(const std::string& message)
{
    json::Value doc = json::Value::MakeObject({});
    doc.Set("type", json::Value::MakeString("startFailed"));
    doc.Set("message", json::Value::MakeString(message));
    SendEvent(doc);
}

void SendErrorEvent(const char* context, const std::string& message)
{
    json::Value doc = json::Value::MakeObject({});
    doc.Set("type", json::Value::MakeString("error"));
    doc.Set("context", json::Value::MakeString(context));
    doc.Set("message", json::Value::MakeString(message));
    SendEvent(doc);
}

// 把本进程日志旁路转发给核心（核心统一写入 app.log，前缀 [player]）
void InstallLogSink()
{
    lwp::log::SetSink([](lwp::log::Level level, std::string_view message) {
        const char* levelText = level == lwp::log::Level::Error ? "error"
                                 : level == lwp::log::Level::Warn ? "warn"
                                                                  : "info";
        json::Value doc = json::Value::MakeObject({});
        doc.Set("type", json::Value::MakeString("log"));
        doc.Set("level", json::Value::MakeString(levelText));
        doc.Set("text", json::Value::MakeString(std::string(message)));
        WriteStdoutLine(json::Serialize(doc));
    });
}

std::string Utf8Path(const std::filesystem::path& path)
{
    return text::WideToUtf8(path.wstring());
}

// 本进程独立的 D3D11 / DComp 设备（仅 web 类型在 attach 时按需创建）
class HostDComp
{
public:
    ~HostDComp() { Shutdown(); }

    HRESULT Init()
    {
        if (dcomp_)
        {
            return S_OK;
        }
        D3D_FEATURE_LEVEL level = D3D_FEATURE_LEVEL_11_0;
        HRESULT hr = D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr,
                                       D3D11_CREATE_DEVICE_BGRA_SUPPORT, nullptr, 0,
                                       D3D11_SDK_VERSION, &device_, &level, &context_);
        if (FAILED(hr))
        {
            Shutdown();
            return hr;
        }
        Microsoft::WRL::ComPtr<IDXGIDevice> dxgiDevice;
        hr = device_.As(&dxgiDevice);
        if (FAILED(hr))
        {
            Shutdown();
            return hr;
        }
        Microsoft::WRL::ComPtr<IDXGIAdapter> adapter;
        hr = dxgiDevice->GetAdapter(&adapter);
        if (FAILED(hr))
        {
            Shutdown();
            return hr;
        }
        hr = adapter->GetParent(IID_PPV_ARGS(&factory_));
        if (FAILED(hr))
        {
            Shutdown();
            return hr;
        }
        hr = DCompositionCreateDevice(dxgiDevice.Get(), IID_PPV_ARGS(&dcomp_));
        if (FAILED(hr))
        {
            Shutdown();
            return hr;
        }
        return S_OK;
    }

    IDCompositionDevice* DComp() const { return dcomp_.Get(); }

    void Shutdown()
    {
        dcomp_.Reset();
        factory_.Reset();
        context_.Reset();
        device_.Reset();
    }

private:
    Microsoft::WRL::ComPtr<ID3D11Device> device_;
    Microsoft::WRL::ComPtr<ID3D11DeviceContext> context_;
    Microsoft::WRL::ComPtr<IDXGIFactory2> factory_;
    Microsoft::WRL::ComPtr<IDCompositionDevice> dcomp_;
};

class PlayerHostApp;
struct DisplayContext
{
    PlayerHostApp* app = nullptr;
    std::size_t index = 0;
};

class PlayerHostApp
{
public:
    explicit PlayerHostApp(HINSTANCE instance) : instance_(instance) {}
    ~PlayerHostApp() { Cleanup(); }

    PlayerHostApp(const PlayerHostApp&) = delete;
    PlayerHostApp& operator=(const PlayerHostApp&) = delete;

    int Run();

    // 显示窗口 WM_DESTROY 回调（主线程）
    void OnDisplayWindowDestroyed(HWND hwnd);

private:
    struct DisplayRecord
    {
        std::size_t index = 0;
        HWND hwnd = nullptr;
        std::unique_ptr<DisplayContext> context;
        Microsoft::WRL::ComPtr<IDCompositionTarget> target;
        Microsoft::WRL::ComPtr<IDCompositionVisual> visual;
    };

    static LRESULT CALLBACK CtrlWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam);
    static LRESULT CALLBACK DisplayWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam);
    LRESULT CtrlProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam);

    bool RegisterClasses();
    bool CreateControllerWindow();
    void StartIpc();
    void StopIpc();
    void IpcReaderMain();
    void DrainIpcLines();
    void HandleCommand(std::string_view line);

    void HandleStart(const json::Value& doc);
    void HandleAttach(const json::Value& doc);
    void HandleDetachAll();
    void HandleShutdown();
    void HandleWindowDestroyed(HWND hwnd);
    void OnActivePollTimer();

    HWND CreateDisplayWindow(HWND hostHwnd, int width, int height, DisplayContext* context);
    bool CreateDCompForRecord(DisplayRecord& record);
    void DetachAllAndDestroyWindows();
    void ShutdownPlayer();
    void Cleanup();

    HINSTANCE instance_ = nullptr;
    HWND ctrl_ = nullptr;
    HANDLE stdin_ = nullptr;
    HANDLE stdout_ = nullptr;
    std::thread ipcThread_;
    std::atomic<bool> ipcStop_{false};
    std::mutex lineMutex_;
    std::deque<std::string> pendingLines_;

    std::unique_ptr<players::Player> player_;
    std::wstring packageType_;
    std::vector<DisplayRecord> displays_;
    HostDComp renderDevice_;
    bool suppressWindowDestroyNotify_ = false;
    bool lastActive_ = false;
    bool cleanedUp_ = false;
};

bool PlayerHostApp::RegisterClasses()
{
    WNDCLASSEXW ctrl = {};
    ctrl.cbSize = sizeof(ctrl);
    ctrl.lpfnWndProc = &PlayerHostApp::CtrlWndProc;
    ctrl.hInstance = instance_;
    ctrl.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    ctrl.lpszClassName = kCtrlClassName;
    if (!RegisterClassExW(&ctrl) && GetLastError() != ERROR_CLASS_ALREADY_EXISTS)
    {
        lwp::log::Error("PlayerHost：注册控制窗口类失败：GetLastError={}", GetLastError());
        return false;
    }

    WNDCLASSEXW display = {};
    display.cbSize = sizeof(display);
    display.lpfnWndProc = &PlayerHostApp::DisplayWndProc;
    display.hInstance = instance_;
    display.lpszClassName = kDisplayClassName;
    display.hCursor = nullptr;
    display.hbrBackground = nullptr;  // 不绘制背景：内容由 DComp/WebView2 或 mpv 子窗口提供
    if (!RegisterClassExW(&display) && GetLastError() != ERROR_CLASS_ALREADY_EXISTS)
    {
        lwp::log::Error("PlayerHost：注册显示窗口类失败：GetLastError={}", GetLastError());
        return false;
    }
    return true;
}

bool PlayerHostApp::CreateControllerWindow()
{
    ctrl_ = CreateWindowExW(WS_EX_TOOLWINDOW, kCtrlClassName, kCtrlWindowTitle, WS_OVERLAPPED, 0,
                            0, 0, 0, nullptr, nullptr, instance_, this);
    if (!ctrl_)
    {
        lwp::log::Error("PlayerHost：创建控制窗口失败：GetLastError={}", GetLastError());
        return false;
    }
    return true;
}

void PlayerHostApp::StartIpc()
{
    stdin_ = GetStdHandle(STD_INPUT_HANDLE);
    stdout_ = GetStdHandle(STD_OUTPUT_HANDLE);
    g_stdout = stdout_;
    InstallLogSink();
    lwp::log::Info("PlayerHost 子进程启动（pid={}）", GetCurrentProcessId());
    if (!stdin_ || stdin_ == INVALID_HANDLE_VALUE || !stdout_ || stdout_ == INVALID_HANDLE_VALUE)
    {
        lwp::log::Error("PlayerHost：标准输入/输出句柄无效，无法与核心通信");
        return;
    }
    ipcStop_.store(false);
    try
    {
        ipcThread_ = std::thread(&PlayerHostApp::IpcReaderMain, this);
    }
    catch (const std::system_error& e)
    {
        lwp::log::Error("PlayerHost：创建 IPC 读取线程失败：{}", e.what());
    }
}

void PlayerHostApp::StopIpc()
{
    ipcStop_.store(true);
    if (ipcThread_.joinable())
    {
        ipcThread_.join();
    }
}

void PlayerHostApp::IpcReaderMain()
{
    std::string pending;
    char buffer[4096];
    for (;;)
    {
        if (ipcStop_.load())
        {
            break;
        }
        DWORD available = 0;
        if (!PeekNamedPipe(stdin_, nullptr, 0, nullptr, &available, nullptr))
        {
            break;  // 核心退出/关闭 stdin
        }
        if (available == 0)
        {
            Sleep(6);
            continue;
        }
        DWORD bytesRead = 0;
        if (!ReadFile(stdin_, buffer, sizeof(buffer), &bytesRead, nullptr) || bytesRead == 0)
        {
            break;
        }
        pending.append(buffer, bytesRead);
        std::size_t newline = 0;
        while ((newline = pending.find('\n')) != std::string::npos)
        {
            std::string line = pending.substr(0, newline);
            pending.erase(0, newline + 1);
            if (!line.empty() && line.back() == '\r')
            {
                line.pop_back();
            }
            if (line.empty())
            {
                continue;
            }
            {
                std::lock_guard<std::mutex> lock(lineMutex_);
                pendingLines_.push_back(std::move(line));
            }
            if (ctrl_)
            {
                PostMessageW(ctrl_, kMsgIpcLine, 0, 0);
            }
        }
        if (pending.size() > 1024 * 1024)
        {
            pending.clear();
        }
    }
    if (!ipcStop_.load() && ctrl_)
    {
        PostMessageW(ctrl_, kMsgIpcClosed, 0, 0);
    }
}

void PlayerHostApp::DrainIpcLines()
{
    std::deque<std::string> lines;
    {
        std::lock_guard<std::mutex> lock(lineMutex_);
        lines.swap(pendingLines_);
    }
    for (const std::string& line : lines)
    {
        HandleCommand(line);
    }
}

void PlayerHostApp::HandleCommand(std::string_view line)
{
    json::Value doc;
    json::ParseError parseError;
    if (!json::Parse(line, doc, &parseError) || !doc.IsObject())
    {
        lwp::log::Warn("PlayerHost：忽略非法 JSON 命令（{}）：{}", parseError.message,
                       line.substr(0, 160));
        return;
    }
    const json::Value* typeValue = doc.Find("type");
    if (!typeValue || !typeValue->IsString())
    {
        return;
    }
    const std::string& type = typeValue->StringValue();
    if (type == "start")
    {
        HandleStart(doc);
        return;
    }
    if (type == "attach")
    {
        HandleAttach(doc);
        return;
    }
    if (type == "detachAll")
    {
        HandleDetachAll();
        return;
    }
    if (type == "shutdown")
    {
        HandleShutdown();
        return;
    }
    if (type == "setPaused")
    {
        const json::Value* paused = doc.Find("paused");
        const json::Value* reason = doc.Find("reason");
        if (player_ && paused && paused->IsBool())
        {
            player_->SetPaused(paused->BoolValue(),
                               reason && reason->IsString() ? std::string_view(reason->StringValue())
                                                            : std::string_view());
        }
        return;
    }
    if (type == "setFrameLimit")
    {
        const json::Value* fps = doc.Find("fps");
        if (player_ && fps && fps->IsNumber())
        {
            player_->SetFrameLimit(static_cast<int>(fps->NumberValue() + 0.5));
        }
        return;
    }
    if (type == "setVolume")
    {
        const json::Value* volume = doc.Find("volume");
        const json::Value* muted = doc.Find("muted");
        if (player_ && volume && volume->IsNumber() && muted && muted->IsBool())
        {
            player_->SetVolume(static_cast<int>(volume->NumberValue()), muted->BoolValue());
        }
        return;
    }
    if (type == "onInput")
    {
        const json::Value* eventValue = doc.Find("event");
        players::InputEvent event;
        if (player_ && eventValue && players::ipc::InputEventFromJson(*eventValue, event))
        {
            player_->OnInput(event);
        }
        return;
    }
    if (type == "properties")
    {
        const json::Value* values = doc.Find("values");
        core::PropertyValues parsed;
        if (player_ && values && players::ipc::PropertyValuesFromJson(*values, parsed))
        {
            player_->OnPropertiesChanged(parsed);
        }
        return;
    }
    if (type == "audio")
    {
        const json::Value* frame = doc.Find("frame");
        core::AudioFrame parsed;
        if (player_ && frame && players::ipc::AudioFrameFromJson(*frame, parsed))
        {
            player_->OnAudioFrame(parsed);
        }
        return;
    }
    if (type == "system")
    {
        const json::Value* state = doc.Find("state");
        core::SystemState parsed;
        if (player_ && state && players::ipc::SystemStateFromJson(*state, parsed))
        {
            player_->OnSystemState(parsed);
        }
        return;
    }
    if (type == "watchdog")
    {
        if (player_)
        {
            player_->OnWatchdog();
        }
        return;
    }
    lwp::log::Warn("PlayerHost：忽略未知命令类型 {}", type);
}

void PlayerHostApp::HandleStart(const json::Value& doc)
{
    const json::Value* packageValue = doc.Find("package");
    core::WallpaperPackage package;
    if (!packageValue || !players::ipc::PackageFromJson(*packageValue, package))
    {
        lwp::log::Error("PlayerHost：start 命令缺少有效的 package");
        SendStartFailed("start 命令缺少有效的 package");
        return;
    }
    ShutdownPlayer();

    std::unique_ptr<players::Player> player = players::PlayerRegistry::Create(package.type);
    if (!player)
    {
        const std::string message =
            "不支持的壁纸类型：" + text::WideToUtf8(package.type);
        lwp::log::Error("PlayerHost：{}", message);
        SendStartFailed(message);
        return;
    }
    if (!player->Start(package))
    {
        const std::string message = text::WideToUtf8(package.type) + " 播放器启动失败";
        lwp::log::Error("PlayerHost：{}", message);
        SendStartFailed(message);
        return;
    }
    player_ = std::move(player);
    packageType_ = package.type;
    lastActive_ = false;
    lwp::log::Info("PlayerHost：播放器已启动（type={}，id={}，root={}）",
                   text::WideToUtf8(package.type), text::WideToUtf8(package.id),
                   Utf8Path(package.root));
    SendSimpleEvent("started");
}

HWND PlayerHostApp::CreateDisplayWindow(HWND hostHwnd, int width, int height,
                                        DisplayContext* context)
{
    if (!hostHwnd || !IsWindow(hostHwnd))
    {
        lwp::log::Error("PlayerHost：宿主窗口无效（hwnd=0x{:X}）",
                        reinterpret_cast<uintptr_t>(hostHwnd));
        return nullptr;
    }
    const DWORD exStyle = WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW | WS_EX_TRANSPARENT;
    // 优先直接以核心宿主窗口为父窗口创建子窗口（跨进程父子窗口允许）
    HWND hwnd = CreateWindowExW(exStyle, kDisplayClassName, L"",
                                WS_CHILD | WS_VISIBLE | WS_CLIPSIBLINGS, 0, 0, width, height,
                                hostHwnd, nullptr, instance_, context);
    if (!hwnd)
    {
        // 回退：先创建顶层窗口，再改样式并 SetParent 到宿主窗口（类似 mpv --wid）
        lwp::log::Warn("PlayerHost：以宿主为父创建子窗口失败（GetLastError={}），尝试顶层窗口回退",
                       GetLastError());
        hwnd = CreateWindowExW(exStyle, kDisplayClassName, L"", WS_POPUP | WS_VISIBLE, 0, 0,
                               width, height, nullptr, nullptr, instance_, context);
        if (hwnd)
        {
            LONG_PTR style = GetWindowLongPtrW(hwnd, GWL_STYLE);
            style &= ~static_cast<LONG_PTR>(WS_POPUP);
            style |= WS_CHILD;
            SetWindowLongPtrW(hwnd, GWL_STYLE, style);
            SetParent(hwnd, hostHwnd);
            SetWindowPos(hwnd, nullptr, 0, 0, width, height,
                         SWP_NOZORDER | SWP_NOACTIVATE | SWP_SHOWWINDOW | SWP_FRAMECHANGED);
            if (GetParent(hwnd) != hostHwnd)
            {
                lwp::log::Error("PlayerHost：SetParent 到宿主窗口失败：GetLastError={}",
                                GetLastError());
                DestroyWindow(hwnd);
                return nullptr;
            }
        }
    }
    if (!hwnd)
    {
        lwp::log::Error("PlayerHost：创建渲染子窗口失败：GetLastError={}", GetLastError());
    }
    return hwnd;
}

bool PlayerHostApp::CreateDCompForRecord(DisplayRecord& record)
{
    const HRESULT initHr = renderDevice_.Init();
    if (FAILED(initHr) || !renderDevice_.DComp())
    {
        lwp::log::Error("PlayerHost：创建本地 D3D11/DComp 设备失败：hr=0x{:08X}",
                        static_cast<unsigned>(initHr));
        return false;
    }
    IDCompositionDevice* dcomp = renderDevice_.DComp();
    HRESULT hr = dcomp->CreateTargetForHwnd(record.hwnd, TRUE, &record.target);
    if (FAILED(hr) || !record.target)
    {
        lwp::log::Error("PlayerHost：CreateTargetForHwnd 失败：hr=0x{:08X}",
                        static_cast<unsigned>(hr));
        return false;
    }
    hr = dcomp->CreateVisual(&record.visual);
    if (FAILED(hr) || !record.visual)
    {
        lwp::log::Error("PlayerHost：CreateVisual 失败：hr=0x{:08X}", static_cast<unsigned>(hr));
        return false;
    }
    hr = record.target->SetRoot(record.visual.Get());
    if (FAILED(hr))
    {
        lwp::log::Error("PlayerHost：DComp SetRoot 失败：hr=0x{:08X}", static_cast<unsigned>(hr));
        return false;
    }
    hr = dcomp->Commit();
    if (FAILED(hr))
    {
        lwp::log::Error("PlayerHost：DComp 初始 Commit 失败：hr=0x{:08X}", static_cast<unsigned>(hr));
        return false;
    }
    return true;
}

void PlayerHostApp::HandleAttach(const json::Value& doc)
{
    if (!player_)
    {
        lwp::log::Warn("PlayerHost：收到 attach 但播放器尚未启动，忽略");
        return;
    }
    const json::Value* displayValue = doc.Find("display");
    const json::Value* hwndValue = doc.Find("hostHwnd");
    if (!displayValue || !displayValue->IsNumber() || !hwndValue || !hwndValue->IsString())
    {
        lwp::log::Warn("PlayerHost：attach 缺少 display 或 hostHwnd");
        return;
    }
    const std::size_t displayIndex =
        static_cast<std::size_t>(std::max(0.0, displayValue->NumberValue()));
    unsigned long long hwndNumber = 0;
    try
    {
        hwndNumber = std::stoull(hwndValue->StringValue());
    }
    catch (...)
    {
        lwp::log::Warn("PlayerHost：attach 的 hostHwnd 无效：{}", hwndValue->StringValue());
        return;
    }
    HWND hostHwnd = reinterpret_cast<HWND>(static_cast<std::uintptr_t>(hwndNumber));
    if (!hostHwnd || !IsWindow(hostHwnd))
    {
        lwp::log::Warn("PlayerHost：attach 的宿主窗口不存在（hwnd=0x{:X}）", hwndNumber);
        return;
    }

    int width = 0;
    int height = 0;
    RECT hostClient = {};
    if (GetClientRect(hostHwnd, &hostClient))
    {
        width = hostClient.right - hostClient.left;
        height = hostClient.bottom - hostClient.top;
    }
    if (width <= 0 || height <= 0)
    {
        const json::Value* w = doc.Find("width");
        const json::Value* h = doc.Find("height");
        width = w && w->IsNumber() ? static_cast<int>(w->NumberValue()) : 1920;
        height = h && h->IsNumber() ? static_cast<int>(h->NumberValue()) : 1080;
    }
    width = std::max(width, 1);
    height = std::max(height, 1);

    const RECT monitorRect = { 0, 0, width, height };

    // 静态图片由系统壁纸负责显示，不需要渲染子窗口
    if (packageType_ == L"image")
    {
        players::DisplayTarget target;
        target.displayIndex = displayIndex;
        target.hwnd = hostHwnd;
        target.monitorRect = monitorRect;
        player_->Attach(target);
        return;
    }

    // 同一显示器重复 attach：先清理旧记录（播放器自身 Attach 也会关闭旧条目）
    for (auto it = displays_.begin(); it != displays_.end(); ++it)
    {
        if (it->index == displayIndex)
        {
            suppressWindowDestroyNotify_ = true;
            if (it->hwnd && IsWindow(it->hwnd))
            {
                DestroyWindow(it->hwnd);
            }
            suppressWindowDestroyNotify_ = false;
            displays_.erase(it);
            break;
        }
    }

    DisplayRecord record;
    record.index = displayIndex;
    record.context = std::make_unique<DisplayContext>();
    record.context->app = this;
    record.context->index = displayIndex;
    record.hwnd = CreateDisplayWindow(hostHwnd, width, height, record.context.get());
    if (!record.hwnd)
    {
        SendErrorEvent("attach", "创建渲染子窗口失败");
        return;
    }
    if (packageType_ == L"web" && !CreateDCompForRecord(record))
    {
        SendErrorEvent("attach", "创建本地 DComp visual 失败");
        suppressWindowDestroyNotify_ = true;
        DestroyWindow(record.hwnd);
        suppressWindowDestroyNotify_ = false;
        return;
    }

    players::DisplayTarget target;
    target.displayIndex = displayIndex;
    target.hwnd = record.hwnd;
    target.monitorRect = monitorRect;
    target.overlayVisual = record.visual.Get();
    target.dcomp = renderDevice_.DComp();
    const HWND windowHwnd = record.hwnd;
    displays_.push_back(std::move(record));
    player_->Attach(target);

    json::Value event = json::Value::MakeObject({});
    event.Set("type", json::Value::MakeString("window"));
    event.Set("display", json::Value::MakeNumber(static_cast<double>(displayIndex)));
    event.Set("hwnd",
              json::Value::MakeString(std::to_string(reinterpret_cast<std::uintptr_t>(windowHwnd))));
    event.Set("width", json::Value::MakeNumber(width));
    event.Set("height", json::Value::MakeNumber(height));
    SendEvent(event);
    lwp::log::Info("PlayerHost：渲染子窗口已创建（display={} hwnd=0x{:X} host=0x{:X} {}x{}）",
                   displayIndex, reinterpret_cast<uintptr_t>(windowHwnd),
                   reinterpret_cast<uintptr_t>(hostHwnd), width, height);
}

void PlayerHostApp::HandleDetachAll()
{
    DetachAllAndDestroyWindows();
}

void PlayerHostApp::HandleShutdown()
{
    lwp::log::Info("PlayerHost：收到 shutdown，关闭播放器并退出");
    ShutdownPlayer();
    if (ctrl_)
    {
        DestroyWindow(ctrl_);  // WM_DESTROY → PostQuitMessage 结束消息循环
    }
}

void PlayerHostApp::HandleWindowDestroyed(HWND hwnd)
{
    const auto it = std::find_if(displays_.begin(), displays_.end(),
                                 [hwnd](const DisplayRecord& record) {
                                     return record.hwnd == hwnd;
                                 });
    if (it == displays_.end())
    {
        return;  // 过期通知（窗口已被重建/替换）
    }
    lwp::log::Warn("PlayerHost：渲染子窗口被外部销毁（hwnd=0x{:X}），卸载所有显示器内容等待核心重挂",
                   reinterpret_cast<uintptr_t>(hwnd));
    DetachAllAndDestroyWindows();
}

void PlayerHostApp::DetachAllAndDestroyWindows()
{
    suppressWindowDestroyNotify_ = true;
    if (player_)
    {
        player_->DetachAll();
    }
    for (DisplayRecord& record : displays_)
    {
        if (record.hwnd && IsWindow(record.hwnd))
        {
            DestroyWindow(record.hwnd);
        }
    }
    displays_.clear();
    suppressWindowDestroyNotify_ = false;
}

void PlayerHostApp::ShutdownPlayer()
{
    suppressWindowDestroyNotify_ = true;
    if (player_)
    {
        player_->Shutdown();
        player_.reset();
    }
    for (DisplayRecord& record : displays_)
    {
        if (record.hwnd && IsWindow(record.hwnd))
        {
            DestroyWindow(record.hwnd);
        }
    }
    displays_.clear();
    renderDevice_.Shutdown();
    suppressWindowDestroyNotify_ = false;
    packageType_.clear();
    lastActive_ = false;
}

void PlayerHostApp::OnActivePollTimer()
{
    if (!player_)
    {
        return;
    }
    const bool active = player_->HasActiveContent();
    if (active == lastActive_)
    {
        return;
    }
    lastActive_ = active;
    json::Value event = json::Value::MakeObject({});
    event.Set("type", json::Value::MakeString("active"));
    event.Set("active", json::Value::MakeBool(active));
    SendEvent(event);
    if (active)
    {
        // 页面刚生效时立即巡检一次：WebView2 组合托管顶层窗口可能在导航完成回调时
        // 尚未创建好，尽早补上 WS_EX_TRANSPARENT 鼠标穿透（核心看门狗也会兜底转发）
        player_->OnWatchdog();
    }
}

void PlayerHostApp::OnDisplayWindowDestroyed(HWND hwnd)
{
    if (suppressWindowDestroyNotify_)
    {
        return;
    }
    if (ctrl_)
    {
        PostMessageW(ctrl_, kMsgWindowDestroyed, 0, reinterpret_cast<LPARAM>(hwnd));
    }
}

LRESULT CALLBACK PlayerHostApp::CtrlWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam)
{
    if (msg == WM_NCCREATE)
    {
        auto* cs = reinterpret_cast<CREATESTRUCTW*>(lParam);
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(cs->lpCreateParams));
        return TRUE;
    }
    auto* self = reinterpret_cast<PlayerHostApp*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    if (self)
    {
        return self->CtrlProc(hwnd, msg, wParam, lParam);
    }
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

LRESULT CALLBACK PlayerHostApp::DisplayWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam)
{
    if (msg == WM_NCCREATE)
    {
        auto* cs = reinterpret_cast<CREATESTRUCTW*>(lParam);
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(cs->lpCreateParams));
        return TRUE;
    }
    auto* context = reinterpret_cast<DisplayContext*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    switch (msg)
    {
    case WM_ERASEBKGND:
        return 1;  // 不擦除背景，避免覆盖 DComp/子窗口内容
    case WM_DESTROY:
        if (context && context->app)
        {
            context->app->OnDisplayWindowDestroyed(hwnd);
        }
        return 0;
    default:
        return DefWindowProcW(hwnd, msg, wParam, lParam);
    }
}

LRESULT PlayerHostApp::CtrlProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam)
{
    switch (msg)
    {
    case kMsgIpcLine:
        DrainIpcLines();
        return 0;
    case kMsgIpcClosed:
        lwp::log::Info("PlayerHost：核心 IPC 管道关闭，退出播放器子进程");
        DestroyWindow(hwnd);
        return 0;
    case kMsgWindowDestroyed:
        HandleWindowDestroyed(reinterpret_cast<HWND>(lParam));
        return 0;
    case WM_TIMER:
        if (wParam == kTimerActivePoll)
        {
            OnActivePollTimer();
        }
        return 0;
    case WM_DESTROY:
        // 不在这里清空 ctrl_：IPC 读取线程可能仍在 PostMessage；由 Cleanup 在 join 后清空
        PostQuitMessage(0);
        return 0;
    default:
        return DefWindowProcW(hwnd, msg, wParam, lParam);
    }
}

void PlayerHostApp::Cleanup()
{
    if (cleanedUp_)
    {
        return;
    }
    cleanedUp_ = true;
    StopIpc();
    ShutdownPlayer();
    if (ctrl_)
    {
        if (IsWindow(ctrl_))
        {
            DestroyWindow(ctrl_);
        }
        ctrl_ = nullptr;
    }
    {
        std::lock_guard<std::mutex> lock(lineMutex_);
        pendingLines_.clear();
    }
}

int PlayerHostApp::Run()
{
    if (!RegisterClasses() || !CreateControllerWindow())
    {
        return 1;
    }
    SetTimer(ctrl_, kTimerActivePoll, kActivePollIntervalMs, nullptr);
    StartIpc();

    MSG msg = {};
    while (GetMessageW(&msg, nullptr, 0, 0) > 0)
    {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
    Cleanup();
    return 0;
}

}  // namespace

int RunPlayerHost(HINSTANCE instance)
{
    PlayerHostApp app(instance);
    return app.Run();
}

}  // namespace lwp::player_host
