#pragma once

#include <windows.h>
#include <dcomp.h>
#include <wrl/client.h>
#include <WebView2.h>

#include <cstddef>
#include <memory>
#include <string>
#include <vector>

namespace lwp::players {

// 同进程 WebView2 播放器：使用 composition hosting 把 HTML 内容挂进宿主窗口的 DComp visual 树。
// MVP 阶段只负责加载本地 index.html + <video>，不包含 JS 事件协议。
class WebPlayer
{
public:
    WebPlayer() = default;
    ~WebPlayer();

    WebPlayer(const WebPlayer&) = delete;
    WebPlayer& operator=(const WebPlayer&) = delete;

    // 启动并异步创建 WebView2 环境；assetDir 为虚拟主机根目录（包含 index.html 与视频文件）。
    // 返回 false 表示同步调用失败；异步失败会写日志并保持未就绪状态。
    bool Start(const std::wstring& assetDir);
    // 关闭所有控制器与 WebView2 环境（退出时调用）
    void Shutdown();

    // 为某台显示器创建 WebView2 控制器并挂到指定 DComp visual（异步完成）
    void Attach(std::size_t displayIndex, HWND hwnd, const RECT& monitorRect,
                IDCompositionVisual* rootVisual, IDCompositionDevice* dcomp);
    void DetachAll();

    // 至少一台显示器已成功加载页面（此时可暂停底层演示动画）
    bool HasActiveContent() const { return activeCount_ > 0; }

private:
    struct DisplayEntry
    {
        std::size_t index = 0;
        HWND hwnd = nullptr;
        RECT rect = {};
        Microsoft::WRL::ComPtr<IDCompositionVisual> rootVisual;
        Microsoft::WRL::ComPtr<IDCompositionDevice> dcomp;
        Microsoft::WRL::ComPtr<ICoreWebView2CompositionController> compController;
        Microsoft::WRL::ComPtr<ICoreWebView2Controller> controller;
        Microsoft::WRL::ComPtr<ICoreWebView2> webview;
        EventRegistrationToken navToken = {};
        EventRegistrationToken processFailedToken = {};
        bool controllerRequested = false;
        bool active = false;
    };

    DisplayEntry* FindEntry(std::size_t displayIndex);
    void CreateControllersWhenReady();
    void CreateController(DisplayEntry& entry);
    void OnControllerCreated(std::size_t displayIndex, ICoreWebView2CompositionController* comp);
    void SetEntryActive(DisplayEntry& entry, bool active);
    void CloseEntry(DisplayEntry& entry);

    Microsoft::WRL::ComPtr<ICoreWebView2Environment> env_;
    bool envRequested_ = false;
    bool envReady_ = false;
    bool envFailed_ = false;
    std::wstring assetDir_;
    std::vector<std::unique_ptr<DisplayEntry>> entries_;
    std::size_t activeCount_ = 0;
};

}  // namespace lwp::players
