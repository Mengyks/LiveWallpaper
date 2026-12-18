// ============================================================================
//  ui_app/thumbnail —— 壁纸缩略图服务（低性能 / 低内存预览）
//
//  缩略图来源（按顺序）：
//    1. 壁纸包自带 thumbnail（wallpaper.json 的 thumbnail 字段）：
//         - SVG 直接使用原文件（矢量、体积极小）
//         - 光栅图用 WIC 缩小为 480 宽的 JPEG 缓存；解码失败则原样使用
//    2. 包内没有 thumbnail：隐藏 WebView2 控制器加载壁纸（web 页或 video 首帧），
//       CapturePreview 抓一张 640×360 JPEG，再用 WIC 缩小为 480 宽 JPEG 缓存到
//       %LOCALAPPDATA%\MSLiveWallpaper\thumbnails\，后续启动直接读缓存。
//
//  生成过程使用带消息泵的等待循环（UI 线程不卡死），由 UiApp 每次只驱动一个任务；
//  缓存文件名由调用方按“壁纸 id + 包内容时间”计算，包更新后自然失效。
// ============================================================================

#pragma once

#include <windows.h>

#include <WebView2.h>

#include <wincodec.h>
#include <wrl.h>

#include <cstdint>
#include <filesystem>
#include <string>

namespace mslwp::ui {

struct ThumbnailRequest
{
    std::wstring packageRoot;   // 包根目录（绝对路径；映射给隐藏 WebView2）
    std::wstring type;          // "web" / "video"
    std::wstring entry;         // 入口相对路径（正斜杠）
};

class ThumbnailService
{
public:
    static constexpr int kThumbWidth = 480;      // 输出缩略图宽度（JPEG）
    static constexpr int kCaptureWidth = 640;    // 抓图视口（16:9）
    static constexpr int kCaptureHeight = 360;

    ThumbnailService() = default;
    ~ThumbnailService();
    ThumbnailService(const ThumbnailService&) = delete;
    ThumbnailService& operator=(const ThumbnailService&) = delete;

    // env 为主窗口 WebView2 环境（必须保持有效）；uiDir 提供 capture.html
    bool Init(Microsoft::WRL::ComPtr<ICoreWebView2Environment> env,
              std::filesystem::path uiDir, std::filesystem::path cacheDir);
    void Shutdown();
    bool ready() const { return env_ && wic_; }

    // 包内自带的缩略图：缩放缓存或直接使用；成功时 outPath 为最终可提供的文件
    bool PrepareProvided(const std::filesystem::path& source,
                         const std::filesystem::path& cacheFile,
                         std::filesystem::path& outPath, std::string& error);

    // 包内没有缩略图：截取壁纸画面生成 JPEG 缓存
    bool Generate(const ThumbnailRequest& request,
                  const std::filesystem::path& cacheFile, std::string& error);

private:
    bool InitWic();
    bool EnsureCaptureWindow();
    bool EncodeFromBitmapSource(IWICBitmapSource* source,
                                const std::filesystem::path& dst, std::string& error);
    bool EncodeFromStream(IStream* stream, const std::filesystem::path& dst,
                          std::string& error);
    bool WaitEvent(HANDLE event, DWORD timeoutMs);
    bool SpinSleep(DWORD durationMs);
    void PumpMessages();

    Microsoft::WRL::ComPtr<ICoreWebView2Environment> env_;
    Microsoft::WRL::ComPtr<IWICImagingFactory> wic_;
    std::filesystem::path uiDir_;
    std::filesystem::path cacheDir_;
    HWND captureHwnd_ = nullptr;
};

}  // namespace mslwp::ui
