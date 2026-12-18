// ============================================================================
//  ui_app/ui_app —— MSLiveWallpaper UI 原型主程序
//
//  组成：
//    - 原生 Win32 主窗口（MSLiveWallpaper），内容区由 WebView2 加载 assets/ui
//    - 系统托盘图标 + 右键菜单（打开主界面 / 暂停恢复 / 静音 / 音量 / 切换壁纸 /
//      设置 / 退出）；左键单击或双击托盘图标显示主界面
//    - 关闭主窗口时隐藏到托盘（不退出），托盘“退出”才真正退出
//    - 全局热键：Ctrl+Alt+P 暂停/继续，Ctrl+Alt+M 静音（被占用时仅告警）
//    - 与界面页面的 JSON 桥（window.chrome.webview）：
//        UI → 宿主：ready / applyWallpaper / setProperty / pickFile / setPaused /
//                   setVolume / setMuted / setTheme / renameWallpaper / setFpsLimit /
//                   importWallpaper（单文件）/ importWallpaperFolder（壁纸包文件夹）/
//                   changeLibraryDir / rescan / openLibraryFolder / quit
//        宿主 → UI：state / current / theme / thumbnail / values / toast / openSettings
//    - 缩略图队列：一次一个，在定时器里驱动缩略图服务（隐藏 WebView2 抓图 + WIC）
//
//  说明：这是 UI 原型，暂停/音量/应用壁纸等状态先保存在本进程（settings.json），
//  后续 Step 5 接入核心服务时，把 action 方法改成向核心 IPC 发消息即可。
// ============================================================================

#pragma once

#include "ui_app/core_client.h"
#include "ui_app/store.h"
#include "ui_app/thumbnail.h"

#include <windows.h>

#include <WebView2.h>
#include <wrl.h>

#include <atomic>
#include <cstdint>
#include <deque>
#include <filesystem>
#include <map>
#include <set>
#include <string>
#include <vector>

namespace mslwp::ui {

// 主窗口类名与“显示主界面”自定义消息（main.cpp 单实例唤起时也使用）
inline constexpr wchar_t kUiWindowClass[] = L"MSLiveWallpaperMainWindow";
inline constexpr UINT kUiMsgShowWindow = WM_APP + 2;

class UiApp
{
public:
    // 启动并运行消息循环；extraLibraries 为命令行 --library 指定的附加壁纸库；
    // startHidden=true（--autostart）时不显示主窗口，只启动核心壁纸并常驻托盘
    int Run(HINSTANCE instance, int showCmd, std::vector<std::filesystem::path> extraLibraries,
            bool startHidden = false);

private:
    // ---- 每个壁纸的运行时信息（缩略图状态）----
    struct ItemRuntime
    {
        std::string thumbStatus = "pending";   // pending / ready / error
        std::filesystem::path thumbFile;
        std::string thumbUrl;
        std::string cacheKey;
    };

    struct ThumbJob
    {
        enum class Kind
        {
            Provided,   // 包内自带 thumbnail → WIC 缩放缓存
            Generate    // 无缩略图 → 隐藏 WebView2 抓图
        };
        Kind kind = Kind::Generate;
        std::wstring id;
        std::filesystem::path source;
        ThumbnailRequest request;
        std::filesystem::path cacheFile;
        std::uint64_t epoch = 0;
    };

    // 等待核心释放当前壁纸后再物理删除的任务（删除正在应用的壁纸时使用）
    struct PendingDelete
    {
        std::wstring id;
        std::wstring title;
        std::filesystem::path dir;
        std::string expectedAppliedId;  // 核心 status 达到该 appliedId 后即可安全物理删除（空=未应用）
        ULONGLONG deadlineTick = 0;
    };

    // ---- 窗口 ----
    static LRESULT CALLBACK StaticWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam);
    LRESULT WndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam);
    bool CreateMainWindow(HINSTANCE instance, int showCmd);
    void ResizeWebViewToClient();
    void ApplyWindowTheme();
    void ShowMainWindow();
    void ToggleWindowVisibility();
    void HideToTray();
    void ExitApp();
    void SendHostVisibility(bool visible);

    // ---- 内存优化：窗口隐藏时挂起/释放 UI WebView2 ----
    bool IsUiEffectivelyVisible() const;
    void OnUiHidden();          // 隐藏/最小化/隐藏启动：暂停预览、挂起 WebView2、启动释放计时器
    void OnUiShown();           // 重新显示：惰性重建或恢复 WebView2 并同步状态
    void SuspendUiWebView();    // TrySuspendAsync + MemoryUsageTargetLevel Low
    void ResumeUiWebView();     // Resume + MemoryUsageTargetLevel Normal
    void ReleaseUiWebView();    // 关闭控制器/释放环境（含缩略图服务持有的 env）
    void CancelUiReleaseTimer();

    // ---- WebView2 ----
    void InitWebView();
    void OnWebViewReady(Microsoft::WRL::ComPtr<ICoreWebView2Controller> controller);
    void SetupWebView();
    void OnWebMessage(const std::string& jsonText,
                      const std::vector<std::filesystem::path>& droppedFiles);
    void OnWebResourceRequested(ICoreWebView2WebResourceRequestedEventArgs* args);
    void OnWebViewFatal(const std::string& message);
    void SendToUi(const lwp::json::Value& message);
    void SendToUiRaw(const std::string& json);
    void SendState();
    void SendCurrent();
    void SendThumbnailMessage(const std::wstring& id);
    void SendToast(const std::string& message, const std::string& level = "info");
    lwp::json::Value BuildStateValue() const;
    lwp::json::Value BuildCurrentValue() const;
    void InjectPreviewBridgeScript();
    void AddPreviewHostMappings();
    std::wstring PreviewHostFor(const std::wstring& id) const;
    std::string BuildPreviewUrl(const LibraryItem& item) const;

    // ---- 壁纸库与缩略图 ----
    void RescanLibrary();
    void RebuildThumbnailPlan();
    void ProcessThumbQueue();
    void EnsureThumbTimer();
    std::string ThumbCacheKey(const LibraryItem& item) const;
    std::string MakeThumbUrl(const std::string& token, const std::string& cacheKey) const;

    // ---- 动作（UI 消息与托盘菜单共用）----
    void ApplyWallpaper(const std::wstring& id);
    void ToggleFavorite(const std::wstring& id);
    void DeleteWallpaper(const std::wstring& id);
    void StartDeleteTimerIfNeeded();
    void ProcessPendingDeletes();
    void FinalizeDeleteWallpaper(PendingDelete pending);
    void TogglePause();
    void SetPausedState(bool paused);
    void SetVolumeState(int volume);
    void ToggleMute();
    void SetMutedState(bool muted);
    void SetThemeState(const std::string& theme);
    void ScheduleSave();
    void SaveNow();
    void BroadcastCurrent();

    // ---- 导入 / 文件选择 ----
    void ImportWallpaperDialog();           // 导入单个/多个壁纸文件（图片/GIF/视频/HTML）
    void ImportWallpaperFiles(const std::vector<std::filesystem::path>& files);
    void ImportDroppedFiles(const std::vector<std::filesystem::path>& files);
    void ImportWallpaperFolderDialog();     // 导入壁纸包文件夹（含 wallpaper.json）
    void ChangeLibraryDirDialog();          // 更改壁纸包存储位置（可迁移现有壁纸）
    void PickPropertyFile(const std::wstring& wallpaperId, const std::string& key);
    std::filesystem::path BrowseForFolder(const wchar_t* title);
    std::filesystem::path BrowseForFile(const wchar_t* title, const wchar_t* filterName,
                                        const wchar_t* filterSpec);
    std::vector<std::filesystem::path> BrowseForWallpaperFiles(const wchar_t* title);

    // ---- 核心壁纸服务（LiveWallpaper.exe）----
    void StartCore();
    void SendCoreCommand(const lwp::json::Value& message);
    void SendInitialCoreState();
    void OnCoreEvent(const std::string& line);
    void OnCoreExited();
    void ApplyCoreStatus(const lwp::json::Value& status);
    void ScheduleCoreRestart();
    void HandleSetAutostart(bool enabled);
    std::filesystem::path CoreExePath() const;

    // ---- 托盘 / 热键 ----
    void AddTrayIcon();
    void RemoveTrayIcon();
    void UpdateTrayTooltip();
    void ShowTrayMenu();
    void HandleTrayCommand(UINT cmd);
    void RegisterGlobalHotkeys();

    // ---- 成员 ----
    HINSTANCE instance_ = nullptr;
    HWND hwnd_ = nullptr;
    HICON icon_ = nullptr;
    HICON iconSmall_ = nullptr;

    AppPaths paths_;
    Store store_;
    std::vector<std::filesystem::path> extraLibraries_;

    // 托盘
    bool trayAdded_ = false;
    bool trayHintShown_ = false;
    UINT taskbarCreatedMsg_ = 0;

    // 热键
    bool hotkeyPause_ = false;
    bool hotkeyMute_ = false;

    // WebView2
    Microsoft::WRL::ComPtr<ICoreWebView2Environment> env_;
    Microsoft::WRL::ComPtr<ICoreWebView2Controller> controller_;
    Microsoft::WRL::ComPtr<ICoreWebView2> webview_;
    EventRegistrationToken webMessageToken_{};
    EventRegistrationToken webResourceToken_{};
    EventRegistrationToken navCompletedToken_{};
    EventRegistrationToken permissionToken_{};
    EventRegistrationToken newWindowToken_{};
    bool uiReady_ = false;
    bool webViewInitStarted_ = false;   // 是否已发起 UI WebView2 创建（懒创建/重建）
    bool uiSuspended_ = false;          // UI WebView2 已挂起（TrySuspend 成功）
    bool uiSuspendPending_ = false;     // TrySuspendAsync 进行中
    bool uiHidden_ = false;             // 窗口当前处于隐藏/最小化状态
    std::uint64_t webViewGeneration_ = 0;  // 每次 InitWebView/Release 递增，过滤过期异步回调
    std::atomic<bool> closing_{false};
    bool exiting_ = false;
    bool pendingExit_ = false;
    bool webviewFailed_ = false;
    bool devToolsEnabled_ = false;
    bool startHidden_ = false;

    // 核心壁纸服务（LiveWallpaper.exe 子进程）与合并后的状态
    CoreClient coreClient_;
    bool coreShutdown_ = false;      // 主动退出流程中，不再自动重启核心
    UINT_PTR coreRetryTimer_ = 0;
    int coreRetryDelayMs_ = 600;     // 失败/退出后重启退避
    bool hasCoreStatus_ = false;
    std::string coreAppliedId_;      // 核心 status 最近一次上报的 appliedId（UTF-8）
    bool coreAggregatePaused_ = false;
    std::vector<std::string> coreReasons_;
    std::vector<std::string> pendingToasts_;  // UI 尚未就绪时暂存的 toast
    std::vector<PendingDelete> pendingDeletes_;
    UINT_PTR deleteTimer_ = 0;

    // 开机自启动 / 实时预览
    bool autostartEnabled_ = false;
    // 当前 UI WebView2 已映射的预览虚拟主机 → 包根目录（UI WebView2 释放重建或
    // 壁纸库目录变化后必须重新映射；只记主机名会在重建后误判为已映射导致预览加载失败）
    std::map<std::wstring, std::wstring> mappedPreviewRoots_;

    // 缩略图
    ThumbnailService thumbs_;
    std::map<std::wstring, ItemRuntime> runtime_;
    std::deque<ThumbJob> thumbQueue_;
    std::map<std::string, std::filesystem::path> thumbTokenPaths_;
    std::uint64_t thumbEpoch_ = 0;
    bool thumbsBusy_ = false;
    UINT_PTR thumbTimer_ = 0;
    UINT_PTR saveTimer_ = 0;
    UINT_PTR uiReleaseTimer_ = 0;
};

}  // namespace mslwp::ui
