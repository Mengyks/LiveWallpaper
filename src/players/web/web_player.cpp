// ============================================================================
//  players/web/web_player 实现
//
//  阅读顺序建议：
//    Start → Attach → CreateController → OnControllerCreated → SetEntryActive
//    → CloseEntry / DetachAll
//
//  关键概念：
//    - 所有 WebView2 创建接口都是异步的（回调通过 WRL::Callback 包装；回调在当前
//      UI 线程由消息循环派发，不需要加锁/不能阻塞）。
//    - 回调里只捕获 `this` 和 displayIndex；要用条目时重新 FindEntry(index)，
//      因为回调到达前上层可能已经 DetachAll 把条目清掉了。
//    - WebView2 的页面资源通过虚拟主机名访问：
//        SetVirtualHostNameToFolderMapping(L"wallpaper.local", assetDir, ALLOW)
//        → https://wallpaper.local/index.html 实际读取 assetDir\index.html
//      好处：相当于同源 http(s) 页面，<video>/fetch/模块脚本/CORS 都正常，
//      不需要把本地路径拼成 file://，也方便以后隔离不同壁纸的资源目录。
// ============================================================================

#include "players/web/web_player.h"

#include "common/log.h"
#include "common/text.h"

#include "WebView2EnvironmentOptions.h"

#include <wrl.h>

#include <cmath>
#include <cstdio>
#include <filesystem>
#include <format>
#include <string>
#include <utility>

namespace lwp::players {
namespace {

// WebView2 用户数据目录（浏览器缓存/cookie/GPUCache 等）：
//   %LOCALAPPDATA%\LiveWallpaper\WebView2
// 每个用户独立、无需管理员权限；不入库（在 LOCALAPPDATA 里，不在仓库目录）
std::wstring WebViewUserDataFolder()
{
    wchar_t buf[MAX_PATH];
    const DWORD n = GetEnvironmentVariableW(L"LOCALAPPDATA", buf, MAX_PATH);
    std::filesystem::path dir;
    if (n > 0 && n < MAX_PATH)
    {
        dir = std::filesystem::path(buf) / L"LiveWallpaper" / L"WebView2";
    }
    else
    {
        std::error_code ec;
        dir = std::filesystem::temp_directory_path(ec) / L"LiveWallpaper" / L"WebView2";
    }
    std::error_code ec;
    std::filesystem::create_directories(dir, ec);
    return dir.wstring();
}

// 宽字符（WebView2 返回的 JSON 是宽字符）转 UTF-8，便于日志/字符串处理
std::string WideToUtf8(std::wstring_view text)
{
    if (text.empty())
    {
        return {};
    }
    const int size = WideCharToMultiByte(
        CP_UTF8, 0, text.data(), static_cast<int>(text.size()), nullptr, 0, nullptr, nullptr);
    if (size <= 0)
    {
        return {};
    }
    std::string out(static_cast<size_t>(size), '\0');
    WideCharToMultiByte(
        CP_UTF8, 0, text.data(), static_cast<int>(text.size()), out.data(), size, nullptr, nullptr);
    return out;
}

// 把相对路径编码成 URL 路径（保留 '/' 和 RFC3986 unreserved 字符，其余按 UTF-8 字节 %XX 编码），
// 例如 "black-hole.html" → "black-hole.html"，"我的 壁纸.html" → "%E6%88%91%E7%9A%84%20%E5%A3%81%E7%BA%B8.html"
std::wstring EncodeUrlPath(const std::wstring& path)
{
    const std::string utf8 = WideToUtf8(path);
    std::string out;
    char hex[4];
    for (const unsigned char c : utf8)
    {
        const bool unreserved =
            (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') ||
            c == '-' || c == '.' || c == '_' || c == '~' || c == '/';
        if (unreserved)
        {
            out.push_back(static_cast<char>(c));
        }
        else
        {
            std::snprintf(hex, sizeof(hex), "%%%02X", c);
            out += hex;
        }
    }
    // 编码结果全是 ASCII，直接逐字节转成宽字符即可
    return std::wstring(out.begin(), out.end());
}

// 构造协议 v2 消息骨架：{"version":2,"type":"..."}
json::Value MakeProtocolMessage(const char* type)
{
    json::Value message = json::Value::MakeObject({});
    message.Set("version", json::Value::MakeNumber(2));
    message.Set("type", json::Value::MakeString(type));
    return message;
}

// 把逗号分隔的暂停原因列表拆成字符串数组（"user,fullscreen" → ["user","fullscreen"]）
std::vector<std::string> SplitCsv(std::string_view text)
{
    std::vector<std::string> out;
    std::size_t start = 0;
    while (start < text.size())
    {
        std::size_t comma = text.find(',', start);
        if (comma == std::string_view::npos)
        {
            comma = text.size();
        }
        if (comma > start)
        {
            out.emplace_back(text.substr(start, comma - start));
        }
        start = comma + 1;
    }
    return out;
}

}  // namespace

WebPlayer::~WebPlayer()
{
    Shutdown();
}

// 启动：只创建一次 WebView2 环境（浏览器进程在这一步起来）。
// 异步回调里拿到环境后，把先到达的 Attach 条目补发控制器创建。
bool WebPlayer::Start(const core::WallpaperPackage& package)
{
    if (envRequested_)
    {
        return true;  // 幂等：环境只需要创建一次
    }
    // 包加载阶段已校验 root/entry 非空且入口文件存在；这里再兜底一次
    const std::wstring assetDir = package.root.wstring();
    const std::wstring entryPage = package.entry;
    if (assetDir.empty() || entryPage.empty())
    {
        return false;
    }
    assetDir_ = assetDir;
    entryPage_ = entryPage;
    // 是否允许推送系统音频频谱（协议 v2 audio 事件）：由壁纸包 manifest 的 permissions 决定
    systemAudioAllowed_ = package.HasPermission(L"system-audio");

    const std::wstring userDataFolder = WebViewUserDataFolder();

    // 可选的环境选项：允许非静音视频也自动播放（当前页面已 muted，作为保险；
    // 不传 options 用默认值也可以工作）
    Microsoft::WRL::ComPtr<CoreWebView2EnvironmentOptions> options =
        Microsoft::WRL::Make<CoreWebView2EnvironmentOptions>();
    if (options)
    {
        options->put_AdditionalBrowserArguments(L"--autoplay-policy=no-user-gesture-required");
    }

    envRequested_ = true;
    // 发起环境创建：完成后回调在 UI 线程执行
    const HRESULT hr = CreateCoreWebView2EnvironmentWithOptions(
        nullptr,  // browserExecutableFolder：nullptr = 使用系统安装的 WebView2 Runtime
        userDataFolder.c_str(),
        options.Get(),
        Microsoft::WRL::Callback<ICoreWebView2CreateCoreWebView2EnvironmentCompletedHandler>(
            [this](HRESULT result, ICoreWebView2Environment* createdEnv) -> HRESULT {
                if (FAILED(result) || !createdEnv)
                {
                    envReady_ = false;
                    envFailed_ = true;
                    log::Error("WebView2 环境创建失败：hr=0x{:08X}，视频壁纸不可用（演示动画兜底）",
                               static_cast<unsigned>(result));
                    return S_OK;
                }
                env_ = createdEnv;  // ComPtr 赋值 = AddRef
                envReady_ = true;
                envFailed_ = false;
                log::Info("WebView2 环境就绪");
                CreateControllersWhenReady();  // 补发之前 Attach 进来的显示器
                return S_OK;
            })
            .Get());
    if (FAILED(hr))
    {
        // 同步调用就失败（比如 Runtime 不存在/参数错误）
        envRequested_ = false;
        envFailed_ = true;
        log::Error("发起 WebView2 环境创建失败：hr=0x{:08X}", static_cast<unsigned>(hr));
        return false;
    }
    return true;
}

void WebPlayer::Shutdown()
{
    DetachAll();     // 先关闭所有控制器（断开 visual/关闭 webview）
    env_.Reset();
    envRequested_ = false;
    envReady_ = false;
    envFailed_ = false;
    assetDir_.clear();
    entryPage_.clear();
    paused_ = false;
}

// 为某台显示器登记一条记录，并在环境就绪时发起控制器创建（异步）。
void WebPlayer::Attach(const DisplayTarget& target)
{
    const std::size_t displayIndex = target.displayIndex;
    HWND hwnd = target.hwnd;
    const RECT& monitorRect = target.monitorRect;
    IDCompositionVisual* rootVisual = target.overlayVisual;
    IDCompositionDevice* dcomp = target.dcomp;
    if (!hwnd || !rootVisual || !dcomp)
    {
        return;
    }

    // 同一显示器重复 Attach：先关闭旧条目
    for (auto it = entries_.begin(); it != entries_.end(); ++it)
    {
        if ((*it)->index == displayIndex)
        {
            CloseEntry(**it);
            entries_.erase(it);
            break;
        }
    }

    auto entry = std::make_unique<DisplayEntry>();
    entry->index = displayIndex;
    entry->hwnd = hwnd;
    entry->rect = monitorRect;
    entry->rootVisual = rootVisual;  // ComPtr 赋值会 AddRef
    entry->dcomp = dcomp;
    entries_.push_back(std::move(entry));

    DisplayEntry& ref = *entries_.back();
    if (envReady_)
    {
        CreateController(ref);
    }
    else if (envFailed_)
    {
        log::Warn("WebView2 环境不可用，显示器 {} 保持演示动画兜底", displayIndex);
    }
    // 环境还在创建中：等 Start 的环境回调里 CreateControllersWhenReady() 补发
}

// 卸载所有显示器的控制器（宿主重建/销毁前）。WebView2 环境保留，重建后可快速复用。
void WebPlayer::DetachAll()
{
    for (auto& entry : entries_)
    {
        CloseEntry(*entry);
    }
    entries_.clear();
    activeCount_ = 0;
}

WebPlayer::DisplayEntry* WebPlayer::FindEntry(std::size_t displayIndex)
{
    for (auto& entry : entries_)
    {
        if (entry->index == displayIndex)
        {
            return entry.get();
        }
    }
    return nullptr;
}

void WebPlayer::CreateControllersWhenReady()
{
    if (!envReady_)
    {
        return;
    }
    // 只给“还没发起过创建”的条目补发；已发起/已关闭的跳过
    for (auto& entry : entries_)
    {
        if (!entry->controllerRequested && !entry->controller && entry->rootVisual && entry->dcomp)
        {
            CreateController(*entry);
        }
    }
}

// 发起 CompositionController 创建。真正拿到对象是在 OnControllerCreated 回调里。
void WebPlayer::CreateController(DisplayEntry& entry)
{
    if (!env_ || entry.controllerRequested || !entry.hwnd || !IsWindow(entry.hwnd))
    {
        return;
    }

    // composition hosting 的创建接口在 Environment3 扩展接口上
    Microsoft::WRL::ComPtr<ICoreWebView2Environment3> env3;
    HRESULT hr = env_.As(&env3);
    if (FAILED(hr) || !env3)
    {
        log::Error("WebView2 环境不支持 composition hosting：hr=0x{:08X}",
                   static_cast<unsigned>(hr));
        return;
    }

    entry.controllerRequested = true;
    const std::size_t index = entry.index;  // 回调里不捕获 entry 指针，只带 index
    hr = env3->CreateCoreWebView2CompositionController(
        entry.hwnd,  // parentWindow：仅用于关联窗口/坐标/生命周期，不会创建子 HWND
        Microsoft::WRL::Callback<ICoreWebView2CreateCoreWebView2CompositionControllerCompletedHandler>(
            [this, index](HRESULT result, ICoreWebView2CompositionController* comp) -> HRESULT {
                if (FAILED(result) || !comp)
                {
                    log::Error("创建 WebView2 CompositionController 失败：display={} hr=0x{:08X}",
                               index, static_cast<unsigned>(result));
                    return S_OK;
                }
                OnControllerCreated(index, comp);
                return S_OK;
            })
            .Get());
    if (FAILED(hr))
    {
        entry.controllerRequested = false;
        log::Error("发起 WebView2 CompositionController 创建失败：display={} hr=0x{:08X}",
                   index, static_cast<unsigned>(hr));
    }
}

// 控制器创建完成后的“装配”流程（全部在 UI 线程执行）：
//   1) 取通用 ICoreWebView2Controller 接口（Bounds/IsVisible/Close 在它上面）
//   2) 把 WebView2 的 visual 树挂到我们的 overlay visual（RootVisualTarget）
//   3) 在同一 DComp 设备上 Commit，让挂载生效
//   4) 设置 Bounds（物理像素）并显示
//   5) 取 ICoreWebView2，配置虚拟主机映射、事件，最后 Navigate 到 index.html
void WebPlayer::OnControllerCreated(std::size_t displayIndex,
                                    ICoreWebView2CompositionController* comp)
{
    DisplayEntry* entry = FindEntry(displayIndex);
    if (!entry)
    {
        // 控制器回来之前显示器已被卸载（DetachAll/重建）：
        // 直接从 comp QI 出 controller 并 Close，避免泄漏一个孤儿控制器。
        Microsoft::WRL::ComPtr<ICoreWebView2Controller> orphan;
        if (SUCCEEDED(comp->QueryInterface(IID_PPV_ARGS(&orphan))) && orphan)
        {
            orphan->Close();
        }
        return;
    }

    entry->compController = comp;
    // CompositionController 对象同时实现了 ICoreWebView2Controller（文档明确保证），QI 出来用
    HRESULT hr = entry->compController.As(&entry->controller);
    if (FAILED(hr) || !entry->controller)
    {
        log::Error("获取 ICoreWebView2Controller 失败：display={} hr=0x{:08X}",
                   displayIndex, static_cast<unsigned>(hr));
        CloseEntry(*entry);
        return;
    }

    // （1）绑定 RootVisualTarget：WebView2 会把自己的 visual 树接到这个 visual 下面。
    //     这个 visual 是 RenderHost 创建的空 overlay visual，位于演示动画 visual 之上，
    //     因此视频页面天然盖住演示动画，同时仍在我们的 DComp visual 树里面。
    hr = entry->compController->put_RootVisualTarget(entry->rootVisual.Get());
    if (FAILED(hr))
    {
        log::Error("WebView2 put_RootVisualTarget 失败：display={} hr=0x{:08X}",
                   displayIndex, static_cast<unsigned>(hr));
        CloseEntry(*entry);
        return;
    }

    // （2）visual 树改动必须在宿主 DComp 设备上 Commit 才会合成到屏幕
    const HRESULT commitHr = entry->dcomp->Commit();
    if (FAILED(commitHr))
    {
        log::Error("WebView2 绑定后 DComp Commit 失败：display={} hr=0x{:08X}",
                   displayIndex, static_cast<unsigned>(commitHr));
        CloseEntry(*entry);
        return;
    }

    // （3）Bounds 按显示器物理像素设置（进程已 Per-Monitor V2 DPI 感知），
    //     让网页视口正好铺满这台显示器；IsVisible 让 WebView2 开始渲染。
    const RECT bounds = {
        0, 0,
        entry->rect.right - entry->rect.left,
        entry->rect.bottom - entry->rect.top,
    };
    hr = entry->controller->put_Bounds(bounds);
    if (FAILED(hr))
    {
        log::Error("WebView2 put_Bounds 失败：display={} hr=0x{:08X}",
                   displayIndex, static_cast<unsigned>(hr));
    }
    entry->controller->put_IsVisible(TRUE);

    // （4）拿 CoreWebView2（网页对象）：后面事件、设置、导航都在它上面操作
    hr = entry->controller->get_CoreWebView2(&entry->webview);
    if (FAILED(hr) || !entry->webview)
    {
        log::Error("WebView2 get_CoreWebView2 失败：display={} hr=0x{:08X}",
                   displayIndex, static_cast<unsigned>(hr));
        CloseEntry(*entry);
        return;
    }

    // （5）虚拟主机映射：assetDir_ 目录映射成 https://wallpaper.local/
    //     该接口在 ICoreWebView2_3 扩展接口上，需要先 QI。
    Microsoft::WRL::ComPtr<ICoreWebView2_3> webview3;
    hr = entry->webview.As(&webview3);
    if (FAILED(hr) || !webview3)
    {
        log::Error("获取 ICoreWebView2_3 失败：display={} hr=0x{:08X}",
                   displayIndex, static_cast<unsigned>(hr));
        CloseEntry(*entry);
        return;
    }
    hr = webview3->SetVirtualHostNameToFolderMapping(
        L"wallpaper.local", assetDir_.c_str(), COREWEBVIEW2_HOST_RESOURCE_ACCESS_KIND_ALLOW);
    if (FAILED(hr))
    {
        log::Error("WebView2 虚拟主机映射失败：display={} hr=0x{:08X}",
                   displayIndex, static_cast<unsigned>(hr));
        CloseEntry(*entry);
        return;
    }

    // （6）WebMessageReceived：接收 JS 通过 chrome.webview.postMessage 发来的消息。
    //     参数 get_WebMessageAsJson 返回一段 JSON 字符串（LPWSTR，需 CoTaskMemFree 释放）；
    //     内容由 OnWebMessage 解析（当前支持 ready / state / error 三种 type）。
    const HRESULT msgEvHr = entry->webview->add_WebMessageReceived(
        Microsoft::WRL::Callback<ICoreWebView2WebMessageReceivedEventHandler>(
            [this, displayIndex](ICoreWebView2*,
                                 ICoreWebView2WebMessageReceivedEventArgs* args) -> HRESULT {
                LPWSTR rawJson = nullptr;
                if (args && SUCCEEDED(args->get_WebMessageAsJson(&rawJson)) && rawJson)
                {
                    const std::string json = WideToUtf8(rawJson);
                    CoTaskMemFree(rawJson);
                    OnWebMessage(displayIndex, json);
                }
                return S_OK;
            })
            .Get(),
        &entry->webMessageToken);

    // （7）NavigationCompleted：页面加载完成后回调。
    //     成功 → SetEntryActive(true)：App 的 16ms 渲染定时器会跳过底层演示动画 Present；
    //     失败 → active=false：底层演示动画继续/恢复显示。
    const HRESULT navEvHr = entry->webview->add_NavigationCompleted(
        Microsoft::WRL::Callback<ICoreWebView2NavigationCompletedEventHandler>(
            [this, displayIndex](ICoreWebView2*,
                                 ICoreWebView2NavigationCompletedEventArgs* args) -> HRESULT {
                BOOL success = FALSE;
                if (args)
                {
                    args->get_IsSuccess(&success);
                }
                if (DisplayEntry* e = FindEntry(displayIndex))
                {
                    SetEntryActive(*e, success != FALSE);
                }
                log::Info("WebView2 页面加载完成：display={} isSuccess={}",
                          displayIndex, success != FALSE);
                return S_OK;
            })
            .Get(),
        &entry->navToken);  // 保存令牌，CloseEntry 时 remove 掉事件订阅

    // （8）ProcessFailed：浏览器/渲染进程崩溃等异常。MVP 阶段不自动重建控制器，
    //     标记 active=false，让底层演示动画恢复显示（日志记录错误原因）。
    const HRESULT failEvHr = entry->webview->add_ProcessFailed(
        Microsoft::WRL::Callback<ICoreWebView2ProcessFailedEventHandler>(
            [this, displayIndex](ICoreWebView2*,
                                 ICoreWebView2ProcessFailedEventArgs* args) -> HRESULT {
                COREWEBVIEW2_PROCESS_FAILED_KIND kind =
                    COREWEBVIEW2_PROCESS_FAILED_KIND_BROWSER_PROCESS_EXITED;
                if (args)
                {
                    args->get_ProcessFailedKind(&kind);
                }
                log::Error("WebView2 进程异常：display={} kind={}，回退演示动画",
                           displayIndex, static_cast<int>(kind));
                if (DisplayEntry* e = FindEntry(displayIndex))
                {
                    SetEntryActive(*e, false);
                }
                return S_OK;
            })
            .Get(),
        &entry->processFailedToken);

    // （8b）CursorChanged：页面光标形状变化（例如按钮上的手型）。
    //      桌面 Shell 拥有实际命中窗口，光标并非 WebView2 直接控制；这里尽力调用
    //      SetCursor 跟随页面光标，每个显示器只记一次日志避免刷屏。
    const HRESULT cursorEvHr = entry->compController->add_CursorChanged(
        Microsoft::WRL::Callback<ICoreWebView2CursorChangedEventHandler>(
            [this, displayIndex](ICoreWebView2CompositionController* sender, IUnknown*) -> HRESULT {
                HCURSOR cursor = nullptr;
                if (sender && SUCCEEDED(sender->get_Cursor(&cursor)) && cursor)
                {
                    SetCursor(cursor);
                    if (DisplayEntry* e = FindEntry(displayIndex); e && !e->cursorLogged)
                    {
                        e->cursorLogged = true;
                        log::Info("WebView2 光标变化：display={}（CursorChanged 已收到）",
                                  displayIndex);
                    }
                }
                return S_OK;
            })
            .Get(),
        &entry->cursorToken);
    log::Info("WebView2 事件注册：display={} navHr=0x{:08X} failHr=0x{:08X} msgHr=0x{:08X} "
              "cursorHr=0x{:08X}",
              displayIndex, static_cast<unsigned>(navEvHr), static_cast<unsigned>(failEvHr),
              static_cast<unsigned>(msgEvHr), static_cast<unsigned>(cursorEvHr));

    // （9）开始导航到映射后的壁纸页面（entryPage_ 由调用方指定，如 index.html 或 black-hole.html）
    const std::wstring url = L"https://wallpaper.local/" + EncodeUrlPath(entryPage_);
    const HRESULT navHr = entry->webview->Navigate(url.c_str());
    log::Info("WebView2 发起导航：display={} url={} hr=0x{:08X}", displayIndex,
              WideToUtf8(url), static_cast<unsigned>(navHr));
}

// 宿主输入路由（Step 2）：InputRouter 把全局鼠标事件归一化为“显示器局部物理像素坐标”，
// 这里转换成 WebView2 的 SendMouseInput 调用。坐标正好等于 put_Bounds 设置的客户区
// （左上角 0,0），所以可以直接作为 POINT 传入。
//   - MOVE / LEFT/RIGHT/MIDDLE DOWN/UP / WHEEL / LEAVE 一一映射到 COREWEBVIEW2_MOUSE_EVENT_KIND；
//   - virtualKeys 带上当前按下的鼠标键与 Shift/Ctrl（WebView2 的 VIRTUAL_KEYS 没有 Alt 位）；
//   - 键盘事件（KeyDown/KeyUp）留给 Step 4。
void WebPlayer::OnInput(const InputEvent& event)
{
    DisplayEntry* entry = FindEntry(event.displayIndex);
    if (!entry || !entry->compController)
    {
        return;
    }
    // 暂停时 InputRouter 已不转发新事件；这里只允许 LEAVE 通过，让页面清除悬停状态
    if (paused_ && event.type != InputEvent::Type::Leave)
    {
        return;
    }

    COREWEBVIEW2_MOUSE_EVENT_KIND kind = COREWEBVIEW2_MOUSE_EVENT_KIND_MOVE;
    UINT32 mouseData = 0;
    switch (event.type)
    {
    case InputEvent::Type::MouseMove:
        kind = COREWEBVIEW2_MOUSE_EVENT_KIND_MOVE;
        break;
    case InputEvent::Type::MouseDown:
        if (event.button == 1)
        {
            kind = COREWEBVIEW2_MOUSE_EVENT_KIND_RIGHT_BUTTON_DOWN;
        }
        else if (event.button == 2)
        {
            kind = COREWEBVIEW2_MOUSE_EVENT_KIND_MIDDLE_BUTTON_DOWN;
        }
        else
        {
            kind = COREWEBVIEW2_MOUSE_EVENT_KIND_LEFT_BUTTON_DOWN;
        }
        break;
    case InputEvent::Type::MouseUp:
        if (event.button == 1)
        {
            kind = COREWEBVIEW2_MOUSE_EVENT_KIND_RIGHT_BUTTON_UP;
        }
        else if (event.button == 2)
        {
            kind = COREWEBVIEW2_MOUSE_EVENT_KIND_MIDDLE_BUTTON_UP;
        }
        else
        {
            kind = COREWEBVIEW2_MOUSE_EVENT_KIND_LEFT_BUTTON_UP;
        }
        break;
    case InputEvent::Type::Wheel:
        kind = COREWEBVIEW2_MOUSE_EVENT_KIND_WHEEL;
        // mouseData 按有符号 32 位解释（WM_MOUSEWHEEL 语义：120 为一格）
        mouseData = static_cast<UINT32>(static_cast<INT32>(event.wheelDelta));
        break;
    case InputEvent::Type::Leave:
        kind = COREWEBVIEW2_MOUSE_EVENT_KIND_LEAVE;
        break;
    default:
        return;  // 键盘事件 Step 4 再接入
    }

    COREWEBVIEW2_MOUSE_EVENT_VIRTUAL_KEYS virtualKeys = COREWEBVIEW2_MOUSE_EVENT_VIRTUAL_KEYS_NONE;
    if (event.mouseButtons & input_flags::kMouseButtonLeft)
    {
        virtualKeys |= COREWEBVIEW2_MOUSE_EVENT_VIRTUAL_KEYS_LEFT_BUTTON;
    }
    if (event.mouseButtons & input_flags::kMouseButtonRight)
    {
        virtualKeys |= COREWEBVIEW2_MOUSE_EVENT_VIRTUAL_KEYS_RIGHT_BUTTON;
    }
    if (event.mouseButtons & input_flags::kMouseButtonMiddle)
    {
        virtualKeys |= COREWEBVIEW2_MOUSE_EVENT_VIRTUAL_KEYS_MIDDLE_BUTTON;
    }
    if (event.modifiers & input_flags::kModifierShift)
    {
        virtualKeys |= COREWEBVIEW2_MOUSE_EVENT_VIRTUAL_KEYS_SHIFT;
    }
    if (event.modifiers & input_flags::kModifierCtrl)
    {
        virtualKeys |= COREWEBVIEW2_MOUSE_EVENT_VIRTUAL_KEYS_CONTROL;
    }

    POINT point = {};
    point.x = static_cast<LONG>(std::lround(event.x));
    point.y = static_cast<LONG>(std::lround(event.y));
    const HRESULT hr = entry->compController->SendMouseInput(kind, virtualKeys, mouseData, point);
    // LEAVE 是尽力而为（宿主窗口销毁/控制器重建瞬间可能返回无效状态），失败不告警；
    // 其他事件失败只记一次，避免鼠标移动高频刷屏。
    if (FAILED(hr) && event.type != InputEvent::Type::Leave && !entry->inputFailLogged)
    {
        entry->inputFailLogged = true;
        log::Warn("WebView2 SendMouseInput 失败：display={} type={} hr=0x{:08X}",
                  event.displayIndex, static_cast<int>(event.type), static_cast<unsigned>(hr));
    }
}

// 处理 JS 通过 chrome.webview.postMessage 发来的 JSON 消息（协议 v2，兼容 version 1）：
//   ready → 页面就绪：标记 ready，并同步当前 state / properties / system（之后 App 推送 audio）
//   state → 页面回传执行暂停/恢复后的真实状态（仅日志）
//   error → 页面上报的错误/视频播放错误
//   非法 JSON / 非对象 / 缺 type / 不支持的版本 / 未知类型：写告警并忽略，不影响宿主运行
void WebPlayer::OnWebMessage(std::size_t displayIndex, std::string_view json)
{
    DisplayEntry* entry = FindEntry(displayIndex);
    if (!entry)
    {
        return;  // 显示器已卸载，消息直接忽略
    }

    json::Value doc;
    json::ParseError parseError;
    if (!json::Parse(json, doc, &parseError))
    {
        log::Warn("JS 事件：display={} 非法 JSON（{}；原始内容：{}）", displayIndex,
                  parseError.message, json);
        return;
    }
    if (!doc.IsObject())
    {
        log::Warn("JS 事件：display={} 顶层不是对象（{}）", displayIndex, json);
        return;
    }
    const json::Value* typeValue = doc.Find("type");
    if (!typeValue || !typeValue->IsString() || typeValue->StringValue().empty())
    {
        log::Warn("JS 事件：display={} 缺少字符串字段 type（{}）", displayIndex, json);
        return;
    }
    const json::Value* versionValue = doc.Find("version");
    const std::int64_t version = versionValue ? versionValue->IntValue(-1) : -1;
    if (version != 1 && version != 2)
    {
        log::Warn("JS 事件：display={} 不支持的协议版本（{}）", displayIndex, json);
        return;
    }

    const std::string& type = typeValue->StringValue();
    if (type == "ready")
    {
        entry->ready = true;
        log::Info("JS 事件：display={} ready（v{}：{}）", displayIndex, version, json);
        // 页面就绪后同步当前状态（重挂/Explorer 重启后状态不丢）
        SendStateTo(*entry);
        if (hasProperties_)
        {
            SendPropertiesTo(*entry);
        }
        if (hasSystemState_)
        {
            SendSystemTo(*entry);
        }
    }
    else if (type == "state")
    {
        log::Info("JS 事件：display={} state（{}）", displayIndex, json);
    }
    else if (type == "error")
    {
        log::Error("JS 事件：display={} error（{}）", displayIndex, json);
    }
    else
    {
        log::Warn("JS 事件：display={} 未知类型 \"{}\"（{}）", displayIndex, type, json);
    }
}

// 协议 v2 state 消息：暂停状态 + 暂停原因数组
std::wstring WebPlayer::BuildStateJson() const
{
    json::Value message = MakeProtocolMessage("state");
    message.Set("paused", json::Value::MakeBool(paused_));
    json::Value reasons = json::Value::MakeArray({});
    if (paused_)
    {
        for (const std::string& reason : SplitCsv(pauseReasons_))
        {
            reasons.Push(json::Value::MakeString(reason));
        }
    }
    message.Set("reasons", reasons);
    return text::Utf8ToWide(json::Serialize(message));
}

// 协议 v2 properties 消息：当前属性值（完整快照，初始化与每次变更都发送）
std::wstring WebPlayer::BuildPropertiesJson() const
{
    json::Value message = MakeProtocolMessage("properties");
    json::Value values = json::Value::MakeObject({});
    for (const auto& [key, value] : propertyValues_)
    {
        values.Set(key, value);
    }
    message.Set("values", values);
    return text::Utf8ToWide(json::Serialize(message));
}

// 协议 v2 system 消息：时间 / 电源 / 显示 / 会话 / 全屏状态
std::wstring WebPlayer::BuildSystemJson(const core::SystemState& state) const
{
    json::Value message = MakeProtocolMessage("system");

    json::Value time = json::Value::MakeObject({});
    time.Set("unixMs", json::Value::MakeNumber(static_cast<double>(state.unixMs)));
    time.Set("utcOffsetMinutes", json::Value::MakeNumber(state.utcOffsetMinutes));
    time.Set("year", json::Value::MakeNumber(state.year));
    time.Set("month", json::Value::MakeNumber(state.month));
    time.Set("day", json::Value::MakeNumber(state.day));
    time.Set("hour", json::Value::MakeNumber(state.hour));
    time.Set("minute", json::Value::MakeNumber(state.minute));
    time.Set("second", json::Value::MakeNumber(state.second));
    time.Set("weekday", json::Value::MakeNumber(state.weekday));
    message.Set("time", time);

    json::Value power = json::Value::MakeObject({});
    power.Set("onAc", json::Value::MakeBool(state.onAcPower));
    power.Set("hasBattery", json::Value::MakeBool(state.hasBattery));
    power.Set("batteryPercent", json::Value::MakeNumber(state.batteryPercent));
    power.Set("charging", json::Value::MakeBool(state.charging));
    message.Set("power", power);

    json::Value display = json::Value::MakeObject({});
    display.Set("count", json::Value::MakeNumber(state.monitorCount));
    display.Set("width", json::Value::MakeNumber(state.primaryWidth));
    display.Set("height", json::Value::MakeNumber(state.primaryHeight));
    display.Set("dpi", json::Value::MakeNumber(state.dpi));
    display.Set("scale", json::Value::MakeNumber(state.scale));
    message.Set("display", display);

    json::Value session = json::Value::MakeObject({});
    session.Set("locked", json::Value::MakeBool(state.sessionLocked));
    session.Set("remote", json::Value::MakeBool(state.remoteSession));
    message.Set("session", session);

    message.Set("fullscreen", json::Value::MakeBool(state.fullscreenAppActive));
    return text::Utf8ToWide(json::Serialize(message));
}

// 向单个页面发送宿主状态事件（PostWebMessageAsJson：JS 侧 event.data 直接是解析好的对象）
void WebPlayer::SendStateTo(DisplayEntry& entry)
{
    if (!entry.webview)
    {
        return;
    }
    const std::wstring json = BuildStateJson();
    const HRESULT hr = entry.webview->PostWebMessageAsJson(json.c_str());
    if (FAILED(hr))
    {
        log::Error("宿主事件发送失败：display={} state paused={} hr=0x{:08X}", entry.index,
                   paused_, static_cast<unsigned>(hr));
        return;
    }
    log::Info("宿主事件：display={} state paused={} reasons=[{}]", entry.index, paused_,
              paused_ ? pauseReasons_ : std::string());
}

void WebPlayer::SendPropertiesTo(DisplayEntry& entry)
{
    if (!entry.webview)
    {
        return;
    }
    const std::wstring json = BuildPropertiesJson();
    const HRESULT hr = entry.webview->PostWebMessageAsJson(json.c_str());
    if (FAILED(hr))
    {
        log::Error("宿主事件发送失败：display={} properties hr=0x{:08X}", entry.index,
                   static_cast<unsigned>(hr));
        return;
    }
    log::Info("宿主事件：display={} properties（{}）", entry.index, WideToUtf8(json));
}

void WebPlayer::SendSystemTo(DisplayEntry& entry)
{
    if (!entry.webview)
    {
        return;
    }
    const std::wstring json = BuildSystemJson(lastSystemState_);
    const HRESULT hr = entry.webview->PostWebMessageAsJson(json.c_str());
    if (FAILED(hr))
    {
        if (!entry.systemLogged)
        {
            entry.systemLogged = true;
            log::Error("宿主事件发送失败：display={} system hr=0x{:08X}", entry.index,
                       static_cast<unsigned>(hr));
        }
        return;
    }
    if (!entry.systemLogged)
    {
        entry.systemLogged = true;
        log::Info("宿主事件：display={} 开始接收 system 状态（约 1Hz/变化时）", entry.index);
    }
}

// 切换暂停状态：保存到 paused_ 与 pauseReasons_，并广播给所有已 ready 的页面。
// 未 ready 的页面在 ready 回调里会自动收到当前状态，不会漏发。
void WebPlayer::SetPaused(bool paused, std::string_view reason)
{
    paused_ = paused;
    pauseReasons_ = paused ? std::string(reason) : std::string();
    std::size_t sent = 0;
    for (auto& entry : entries_)
    {
        if (entry->ready)
        {
            SendStateTo(*entry);
            ++sent;
        }
    }
    log::Info("WebPlayer 暂停状态：paused={}（原因：{}），通知 {} 个就绪页面", paused_,
              reason.empty() ? std::string_view("无") : reason, sent);
}

// Step 3 宿主服务事件：属性值变化（初始化时 App 也会调用一次）
void WebPlayer::OnPropertiesChanged(const core::PropertyValues& values)
{
    hasProperties_ = true;
    propertyValues_ = values;
    std::size_t sent = 0;
    for (auto& entry : entries_)
    {
        if (entry->ready)
        {
            SendPropertiesTo(*entry);
            ++sent;
        }
    }
    log::Info("宿主事件：properties 已更新（{} 项），通知 {} 个就绪页面", values.size(), sent);
}

// Step 3 宿主服务事件：音频频谱帧（约 30Hz）。
// 仅当壁纸包声明 system-audio 权限、当前未暂停且页面已 ready 时投递；
// 暂停时直接丢弃（音乐可视化随 PauseState 同步暂停/恢复）。
void WebPlayer::OnAudioFrame(const core::AudioFrame& frame)
{
    if (!systemAudioAllowed_ || paused_)
    {
        return;
    }
    bool anyReady = false;
    for (const auto& entry : entries_)
    {
        if (entry->ready)
        {
            anyReady = true;
            break;
        }
    }
    if (!anyReady)
    {
        return;
    }

    json::Value message = MakeProtocolMessage("audio");
    json::Value bands = json::Value::MakeArray({});
    for (const float value : frame.bands)
    {
        // 保留 3 位小数：减小消息体积；静音时四舍五入为 0
        const double rounded = std::round(static_cast<double>(value) * 1000.0) / 1000.0;
        bands.Push(json::Value::MakeNumber(rounded));
    }
    message.Set("bands", bands);
    const std::wstring json = text::Utf8ToWide(json::Serialize(message));

    for (auto& entry : entries_)
    {
        if (!entry->ready || !entry->webview)
        {
            continue;
        }
        const HRESULT hr = entry->webview->PostWebMessageAsJson(json.c_str());
        if (FAILED(hr))
        {
            if (!entry->audioFailLogged)
            {
                entry->audioFailLogged = true;
                log::Error("宿主事件发送失败：display={} audio hr=0x{:08X}", entry->index,
                           static_cast<unsigned>(hr));
            }
            continue;
        }
        if (!entry->audioLogged)
        {
            entry->audioLogged = true;
            log::Info("宿主事件：display={} 开始推送 audio 频谱（{} 段，约 30Hz）", entry->index,
                      core::kAudioBandCount);
        }
    }
}

// Step 3 宿主服务事件：系统状态快照（约 1Hz 或变化时）
void WebPlayer::OnSystemState(const core::SystemState& state)
{
    hasSystemState_ = true;
    lastSystemState_ = state;
    for (auto& entry : entries_)
    {
        if (entry->ready)
        {
            SendSystemTo(*entry);
        }
    }
}

void WebPlayer::SetEntryActive(DisplayEntry& entry, bool active)
{
    if (entry.active == active)
    {
        return;
    }
    entry.active = active;
    if (active)
    {
        ++activeCount_;
    }
    else if (activeCount_ > 0)
    {
        --activeCount_;
    }
}

// 关闭一个显示器条目：先摘事件/解绑 visual，再 Close 控制器，最后释放 COM 引用。
// 注意：put_RootVisualTarget(nullptr) 把 WebView2 的 visual 树从我们的 overlay 上断开；
// 之后 RenderHost 再释放 visual 就不会有悬空引用。
void WebPlayer::CloseEntry(DisplayEntry& entry)
{
    SetEntryActive(entry, false);

    if (entry.webview)
    {
        if (entry.navToken.value != 0)
        {
            entry.webview->remove_NavigationCompleted(entry.navToken);
        }
        if (entry.processFailedToken.value != 0)
        {
            entry.webview->remove_ProcessFailed(entry.processFailedToken);
        }
        if (entry.webMessageToken.value != 0)
        {
            entry.webview->remove_WebMessageReceived(entry.webMessageToken);
        }
    }
    if (entry.compController)
    {
        if (entry.cursorToken.value != 0)
        {
            entry.compController->remove_CursorChanged(entry.cursorToken);
            entry.cursorToken = {};
        }
        entry.compController->put_RootVisualTarget(nullptr);  // 断开 visual
    }
    if (entry.controller)
    {
        entry.controller->Close();  // 销毁 WebView2 控制器/网页；后续回调不会再进来
    }

    entry.webview.Reset();
    entry.controller.Reset();
    entry.compController.Reset();
    entry.rootVisual.Reset();
    entry.dcomp.Reset();
    entry.controllerRequested = false;
    entry.active = false;
    entry.ready = false;
    entry.webMessageToken = {};
    entry.cursorToken = {};
    entry.inputFailLogged = false;
    entry.cursorLogged = false;
    entry.audioLogged = false;
    entry.audioFailLogged = false;
    entry.systemLogged = false;
}

}  // namespace lwp::players
