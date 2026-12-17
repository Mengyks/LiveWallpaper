#include "players/web/web_player.h"

#include "common/log.h"

#include "WebView2EnvironmentOptions.h"

#include <wrl.h>

#include <filesystem>
#include <utility>

namespace lwp::players {
namespace {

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

}  // namespace

WebPlayer::~WebPlayer()
{
    Shutdown();
}

bool WebPlayer::Start(const std::wstring& assetDir)
{
    if (envRequested_)
    {
        return true;
    }
    if (assetDir.empty())
    {
        return false;
    }
    assetDir_ = assetDir;

    const std::wstring userDataFolder = WebViewUserDataFolder();

    // 允许 HTML 中 muted 之外的视频也能自动播放（当前页面已 muted，作为保险）
    Microsoft::WRL::ComPtr<CoreWebView2EnvironmentOptions> options =
        Microsoft::WRL::Make<CoreWebView2EnvironmentOptions>();
    if (options)
    {
        options->put_AdditionalBrowserArguments(L"--autoplay-policy=no-user-gesture-required");
    }

    envRequested_ = true;
    const HRESULT hr = CreateCoreWebView2EnvironmentWithOptions(
        nullptr, userDataFolder.c_str(), options.Get(),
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
                env_ = createdEnv;
                envReady_ = true;
                envFailed_ = false;
                log::Info("WebView2 环境就绪");
                CreateControllersWhenReady();
                return S_OK;
            })
            .Get());
    if (FAILED(hr))
    {
        envRequested_ = false;
        envFailed_ = true;
        log::Error("发起 WebView2 环境创建失败：hr=0x{:08X}", static_cast<unsigned>(hr));
        return false;
    }
    return true;
}

void WebPlayer::Shutdown()
{
    DetachAll();
    env_.Reset();
    envRequested_ = false;
    envReady_ = false;
    envFailed_ = false;
    assetDir_.clear();
}

void WebPlayer::Attach(std::size_t displayIndex, HWND hwnd, const RECT& monitorRect,
                       IDCompositionVisual* rootVisual, IDCompositionDevice* dcomp)
{
    if (!hwnd || !rootVisual || !dcomp)
    {
        return;
    }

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
    entry->rootVisual = rootVisual;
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
}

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
    for (auto& entry : entries_)
    {
        if (!entry->controllerRequested && !entry->controller && entry->rootVisual && entry->dcomp)
        {
            CreateController(*entry);
        }
    }
}

void WebPlayer::CreateController(DisplayEntry& entry)
{
    if (!env_ || entry.controllerRequested || !entry.hwnd || !IsWindow(entry.hwnd))
    {
        return;
    }

    Microsoft::WRL::ComPtr<ICoreWebView2Environment3> env3;
    HRESULT hr = env_.As(&env3);
    if (FAILED(hr) || !env3)
    {
        log::Error("WebView2 环境不支持 composition hosting：hr=0x{:08X}",
                   static_cast<unsigned>(hr));
        return;
    }

    entry.controllerRequested = true;
    const std::size_t index = entry.index;
    hr = env3->CreateCoreWebView2CompositionController(
        entry.hwnd,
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

void WebPlayer::OnControllerCreated(std::size_t displayIndex,
                                    ICoreWebView2CompositionController* comp)
{
    DisplayEntry* entry = FindEntry(displayIndex);
    if (!entry)
    {
        // 对应显示器已卸载：直接关闭新控制器
        Microsoft::WRL::ComPtr<ICoreWebView2Controller> orphan;
        if (SUCCEEDED(comp->QueryInterface(IID_PPV_ARGS(&orphan))) && orphan)
        {
            orphan->Close();
        }
        return;
    }

    entry->compController = comp;
    HRESULT hr = entry->compController.As(&entry->controller);
    if (FAILED(hr) || !entry->controller)
    {
        log::Error("获取 ICoreWebView2Controller 失败：display={} hr=0x{:08X}",
                   displayIndex, static_cast<unsigned>(hr));
        CloseEntry(*entry);
        return;
    }

    // 先绑定 RootVisualTarget 再提交 DComp：WebView2 的 visual 树会挂到我们的 overlay visual 下
    hr = entry->compController->put_RootVisualTarget(entry->rootVisual.Get());
    if (FAILED(hr))
    {
        log::Error("WebView2 put_RootVisualTarget 失败：display={} hr=0x{:08X}",
                   displayIndex, static_cast<unsigned>(hr));
        CloseEntry(*entry);
        return;
    }
    const HRESULT commitHr = entry->dcomp->Commit();
    if (FAILED(commitHr))
    {
        log::Error("WebView2 绑定后 DComp Commit 失败：display={} hr=0x{:08X}",
                   displayIndex, static_cast<unsigned>(commitHr));
        CloseEntry(*entry);
        return;
    }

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

    hr = entry->controller->get_CoreWebView2(&entry->webview);
    if (FAILED(hr) || !entry->webview)
    {
        log::Error("WebView2 get_CoreWebView2 失败：display={} hr=0x{:08X}",
                   displayIndex, static_cast<unsigned>(hr));
        CloseEntry(*entry);
        return;
    }

    // 虚拟主机映射：assets 目录映射为 https://wallpaper.local/，避免 file:// 跨域限制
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
        &entry->navToken);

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
    log::Info("WebView2 事件注册：display={} navHr=0x{:08X} failHr=0x{:08X}",
              displayIndex, static_cast<unsigned>(navEvHr), static_cast<unsigned>(failEvHr));

    const HRESULT navHr = entry->webview->Navigate(L"https://wallpaper.local/index.html");
    log::Info("WebView2 发起导航：display={} hr=0x{:08X}", displayIndex,
              static_cast<unsigned>(navHr));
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
    }
    if (entry.compController)
    {
        entry.compController->put_RootVisualTarget(nullptr);
    }
    if (entry.controller)
    {
        entry.controller->Close();
    }

    entry.webview.Reset();
    entry.controller.Reset();
    entry.compController.Reset();
    entry.rootVisual.Reset();
    entry.dcomp.Reset();
    entry.controllerRequested = false;
    entry.active = false;
}

}  // namespace lwp::players
