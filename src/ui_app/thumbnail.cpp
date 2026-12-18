// ============================================================================
//  ui_app/thumbnail 实现
//
//  隐藏捕获流程（Generate）：
//    隐藏宿主窗口 → CreateCoreWebView2Controller(640×360, RasterizationScale=1)
//    → 虚拟主机映射 capture-pkg.local=壁纸包目录、capture-ui.local=assets/ui
//    → 导航到壁纸页面（video 类型走 capture.html 的 <video>）
//    → 等 NavigationCompleted +（ready 消息 / 固定渲染延迟）
//    → CapturePreview(JPEG) → WIC 解码 → 缩放到 480 宽 → JPEG 编码写缓存
//  每一步等待都用带消息泵的 WaitEvent，主窗口在生成期间仍可响应。
// ============================================================================

#include "ui_app/thumbnail.h"

#include "common/log.h"
#include "common/text.h"

#include <objbase.h>
#include <shlwapi.h>

#include <algorithm>
#include <cmath>
#include <cwctype>
#include <format>
#include <memory>
#include <string_view>
#include <system_error>

namespace mslwp::ui {

namespace log = lwp::log;

namespace {

// 把相对路径编码成 URL 路径（保留 '/' 和 unreserved 字符，其余按 UTF-8 字节编码）
std::wstring EncodeUrlPath(std::wstring_view text)
{
    const std::string utf8 = lwp::text::WideToUtf8(text);
    static constexpr wchar_t kHex[] = L"0123456789ABCDEF";
    std::wstring out;
    out.reserve(utf8.size() * 3);
    for (const unsigned char c : utf8)
    {
        const bool unreserved = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                                (c >= '0' && c <= '9') || c == '-' || c == '_' || c == '.' ||
                                c == '~' || c == '/';
        if (unreserved)
        {
            out.push_back(static_cast<wchar_t>(c));
        }
        else
        {
            out.push_back(L'%');
            out.push_back(kHex[c >> 4]);
            out.push_back(kHex[c & 0x0F]);
        }
    }
    return out;
}

std::wstring LowerExtension(const std::filesystem::path& path)
{
    std::wstring ext = path.extension().wstring();
    for (wchar_t& c : ext)
    {
        c = static_cast<wchar_t>(std::towlower(c));
    }
    return ext;
}

}  // namespace

ThumbnailService::~ThumbnailService()
{
    Shutdown();
}

bool ThumbnailService::Init(Microsoft::WRL::ComPtr<ICoreWebView2Environment> env,
                            std::filesystem::path uiDir, std::filesystem::path cacheDir)
{
    Shutdown();
    if (!env)
    {
        return false;
    }
    env_ = std::move(env);
    uiDir_ = std::move(uiDir);
    cacheDir_ = std::move(cacheDir);
    std::error_code ec;
    std::filesystem::create_directories(cacheDir_, ec);
    // 清理上次异常退出遗留的未完成缩略图临时文件
    if (!ec)
    {
        for (std::filesystem::directory_iterator it(cacheDir_, ec), end; !ec && it != end;
             it.increment(ec))
        {
            if (it->path().extension() == L".tmp")
            {
                std::error_code rmEc;
                std::filesystem::remove(it->path(), rmEc);
            }
        }
        ec.clear();
    }

    if (!InitWic())
    {
        log::Warn("缩略图服务：WIC 工厂创建失败，无法缩放/生成缩略图");
        env_.Reset();
        return false;
    }
    log::Info("缩略图服务已初始化：缓存目录={}", lwp::text::WideToUtf8(cacheDir_.wstring()));
    return true;
}

void ThumbnailService::Shutdown()
{
    if (captureHwnd_ && IsWindow(captureHwnd_))
    {
        DestroyWindow(captureHwnd_);
    }
    captureHwnd_ = nullptr;
    wic_.Reset();
    env_.Reset();
}

bool ThumbnailService::InitWic()
{
    if (wic_)
    {
        return true;
    }
    const HRESULT hr = CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER,
                                        IID_PPV_ARGS(&wic_));
    return SUCCEEDED(hr) && wic_;
}

bool ThumbnailService::EnsureCaptureWindow()
{
    if (captureHwnd_ && IsWindow(captureHwnd_))
    {
        return true;
    }
    constexpr wchar_t kClass[] = L"MSLiveWallpaperThumbCaptureWindow";
    const HINSTANCE instance = GetModuleHandleW(nullptr);
    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = DefWindowProcW;
    wc.hInstance = instance;
    wc.lpszClassName = kClass;
    RegisterClassExW(&wc);  // 已注册时返回 0，忽略

    captureHwnd_ = CreateWindowExW(WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE, kClass, L"", WS_POPUP,
                                   -32000, -32000, kCaptureWidth, kCaptureHeight, nullptr,
                                   nullptr, instance, nullptr);
    if (!captureHwnd_)
    {
        return false;
    }
    // 放到屏幕外但保持“可见”，让 WebView2 正常渲染（CapturePreview 才能抓到非空白画面）
    ShowWindow(captureHwnd_, SW_SHOWNOACTIVATE);
    return true;
}

void ThumbnailService::PumpMessages()
{
    MSG msg;
    while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE))
    {
        if (msg.message == WM_QUIT)
        {
            // 生成过程中收到退出：重新投递，保证主消息循环还能看到 WM_QUIT
            PostQuitMessage(static_cast<int>(msg.wParam));
            continue;
        }
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
}

bool ThumbnailService::WaitEvent(HANDLE event, DWORD timeoutMs)
{
    if (!event)
    {
        return false;
    }
    const ULONGLONG start = GetTickCount64();
    for (;;)
    {
        if (WaitForSingleObject(event, 0) == WAIT_OBJECT_0)
        {
            return true;
        }
        if (GetTickCount64() - start >= timeoutMs)
        {
            return false;
        }
        PumpMessages();
        WaitForSingleObject(event, 4);
    }
}

bool ThumbnailService::SpinSleep(DWORD durationMs)
{
    const ULONGLONG start = GetTickCount64();
    for (;;)
    {
        PumpMessages();
        const ULONGLONG elapsed = GetTickCount64() - start;
        if (elapsed >= durationMs)
        {
            return true;
        }
        const ULONGLONG remain = durationMs - elapsed;
        Sleep(static_cast<DWORD>(std::min<ULONGLONG>(8, remain)));
    }
}

bool ThumbnailService::EncodeFromBitmapSource(IWICBitmapSource* source,
                                              const std::filesystem::path& dst,
                                              std::string& error)
{
    if (!wic_ || !source)
    {
        error = "WIC 未初始化或缩略图源为空";
        return false;
    }
    UINT srcW = 0;
    UINT srcH = 0;
    HRESULT hr = source->GetSize(&srcW, &srcH);
    if (FAILED(hr) || srcW == 0 || srcH == 0)
    {
        error = "缩略图源尺寸无效";
        return false;
    }
    const UINT targetW = std::min<UINT>(srcW, static_cast<UINT>(kThumbWidth));
    const UINT targetH = std::max<UINT>(
        1, static_cast<UINT>(std::lround(static_cast<double>(srcH) * targetW / srcW)));

    Microsoft::WRL::ComPtr<IWICBitmapScaler> scaler;
    IWICBitmapSource* scaled = source;
    if (targetW != srcW || targetH != srcH)
    {
        hr = wic_->CreateBitmapScaler(&scaler);
        if (FAILED(hr))
        {
            error = "创建 WIC 缩放器失败";
            return false;
        }
        hr = scaler->Initialize(source, targetW, targetH, WICBitmapInterpolationModeFant);
        if (FAILED(hr))
        {
            error = "WIC 缩放初始化失败";
            return false;
        }
        scaled = scaler.Get();
    }

    Microsoft::WRL::ComPtr<IWICFormatConverter> converter;
    hr = wic_->CreateFormatConverter(&converter);
    if (SUCCEEDED(hr))
    {
        hr = converter->Initialize(scaled, GUID_WICPixelFormat24bppBGR,
                                   WICBitmapDitherTypeNone, nullptr, 0.0,
                                   WICBitmapPaletteTypeCustom);
    }
    if (FAILED(hr))
    {
        error = "WIC 像素格式转换失败";
        return false;
    }

    std::error_code ec;
    if (!dst.parent_path().empty())
    {
        std::filesystem::create_directories(dst.parent_path(), ec);
    }
    std::filesystem::path tmp = dst;
    tmp += L".tmp";
    std::error_code rmEc;
    std::filesystem::remove(tmp, rmEc);

    Microsoft::WRL::ComPtr<IWICStream> stream;
    hr = wic_->CreateStream(&stream);
    if (SUCCEEDED(hr))
    {
        hr = stream->InitializeFromFilename(tmp.c_str(), GENERIC_WRITE);
    }
    if (FAILED(hr))
    {
        error = "无法创建缩略图输出文件：" + lwp::text::WideToUtf8(tmp.wstring());
        return false;
    }

    Microsoft::WRL::ComPtr<IWICBitmapEncoder> encoder;
    hr = wic_->CreateEncoder(GUID_ContainerFormatJpeg, nullptr, &encoder);
    if (SUCCEEDED(hr))
    {
        hr = encoder->Initialize(stream.Get(), WICBitmapEncoderNoCache);
    }
    Microsoft::WRL::ComPtr<IWICBitmapFrameEncode> frame;
    Microsoft::WRL::ComPtr<IPropertyBag2> props;
    if (SUCCEEDED(hr))
    {
        hr = encoder->CreateNewFrame(&frame, &props);
    }
    if (SUCCEEDED(hr) && props)
    {
        PROPBAG2 option{};
        option.pstrName = const_cast<LPOLESTR>(L"ImageQuality");
        VARIANT value;
        VariantInit(&value);
        value.vt = VT_R4;
        value.fltVal = 0.82f;
        props->Write(1, &option, &value);
        VariantClear(&value);
    }
    if (SUCCEEDED(hr))
    {
        hr = frame->Initialize(props.Get());
    }
    if (SUCCEEDED(hr))
    {
        hr = frame->SetSize(targetW, targetH);
    }
    WICPixelFormatGUID pixelFormat = GUID_WICPixelFormat24bppBGR;
    if (SUCCEEDED(hr))
    {
        hr = frame->SetPixelFormat(&pixelFormat);
    }
    if (SUCCEEDED(hr))
    {
        hr = frame->WriteSource(converter.Get(), nullptr);
    }
    if (SUCCEEDED(hr))
    {
        hr = frame->Commit();
    }
    if (SUCCEEDED(hr))
    {
        hr = encoder->Commit();
    }
    if (SUCCEEDED(hr))
    {
        hr = stream->Commit(STGC_DEFAULT);
    }
    // 必须先释放所有持有 IWICStream 的 COM 对象，文件句柄才会关闭；
    // 否则紧接着的 MoveFileEx 会因共享冲突（ERROR_SHARING_VIOLATION=32）失败
    frame.Reset();
    props.Reset();
    encoder.Reset();
    stream.Reset();
    if (FAILED(hr))
    {
        std::filesystem::remove(tmp, rmEc);
        error = std::format("缩略图 JPEG 编码失败（hr=0x{:08X}）", static_cast<unsigned>(hr));
        return false;
    }

    if (!MoveFileExW(tmp.c_str(), dst.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH))
    {
        const DWORD err = GetLastError();
        std::filesystem::remove(tmp, rmEc);
        error = std::format("保存缩略图失败（GetLastError={}）", err);
        return false;
    }
    return true;
}

bool ThumbnailService::EncodeFromStream(IStream* stream, const std::filesystem::path& dst,
                                        std::string& error)
{
    if (!wic_ || !stream)
    {
        error = "WIC 未初始化或抓图流为空";
        return false;
    }
    Microsoft::WRL::ComPtr<IWICBitmapDecoder> decoder;
    HRESULT hr = wic_->CreateDecoderFromStream(stream, nullptr, WICDecodeMetadataCacheOnLoad,
                                               &decoder);
    if (FAILED(hr))
    {
        error = std::format("WIC 解码抓图失败（hr=0x{:08X}）", static_cast<unsigned>(hr));
        return false;
    }
    Microsoft::WRL::ComPtr<IWICBitmapFrameDecode> frame;
    hr = decoder->GetFrame(0, &frame);
    if (FAILED(hr) || !frame)
    {
        error = "WIC 读取抓图帧失败";
        return false;
    }
    return EncodeFromBitmapSource(frame.Get(), dst, error);
}

bool ThumbnailService::PrepareProvided(const std::filesystem::path& source,
                                       const std::filesystem::path& cacheFile,
                                       std::filesystem::path& outPath, std::string& error)
{
    outPath.clear();
    error.clear();
    std::error_code ec;
    if (!std::filesystem::is_regular_file(source, ec))
    {
        error = "包内缩略图文件不存在";
        return false;
    }
    // SVG 是矢量图、体积小：直接提供原文件
    if (LowerExtension(source) == L".svg")
    {
        outPath = source;
        return true;
    }
    if (!wic_)
    {
        outPath = source;
        error = "WIC 未初始化，直接使用原缩略图";
        return true;
    }

    Microsoft::WRL::ComPtr<IWICBitmapDecoder> decoder;
    HRESULT hr = wic_->CreateDecoderFromFilename(source.c_str(), nullptr, GENERIC_READ,
                                                 WICDecodeMetadataCacheOnLoad, &decoder);
    if (SUCCEEDED(hr))
    {
        Microsoft::WRL::ComPtr<IWICBitmapFrameDecode> frame;
        hr = decoder->GetFrame(0, &frame);
        std::string encodeError;
        if (SUCCEEDED(hr) && frame &&
            EncodeFromBitmapSource(frame.Get(), cacheFile, encodeError))
        {
            outPath = cacheFile;
            return true;
        }
        if (error.empty() && !encodeError.empty())
        {
            error = encodeError;
        }
    }
    // 解码/缩放失败：原样提供包内文件（WebView2 可能仍能显示，如 WebP）
    outPath = source;
    if (error.empty())
    {
        error = "包内缩略图无法解码，直接使用原文件";
    }
    return true;
}

bool ThumbnailService::Generate(const ThumbnailRequest& request,
                                const std::filesystem::path& cacheFile, std::string& error)
{
    error.clear();
    if (!env_ || !wic_)
    {
        error = "缩略图服务未初始化";
        return false;
    }
    if (request.packageRoot.empty() || request.entry.empty())
    {
        error = "壁纸包信息不完整";
        return false;
    }
    if (!EnsureCaptureWindow())
    {
        error = "创建缩略图捕获窗口失败";
        return false;
    }

    // 1) 创建隐藏的窗口化 WebView2 控制器
    struct ControllerWait
    {
        HANDLE event = nullptr;
        HRESULT hr = E_FAIL;
        Microsoft::WRL::ComPtr<ICoreWebView2Controller> controller;
    };
    auto cw = std::make_shared<ControllerWait>();
    cw->event = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (!cw->event)
    {
        error = "CreateEvent 失败";
        return false;
    }
    const HRESULT reqHr = env_->CreateCoreWebView2Controller(
        captureHwnd_,
        Microsoft::WRL::Callback<ICoreWebView2CreateCoreWebView2ControllerCompletedHandler>(
            [cw](HRESULT result, ICoreWebView2Controller* controller) -> HRESULT {
                cw->hr = result;
                cw->controller = controller;
                SetEvent(cw->event);
                return S_OK;
            })
            .Get());
    const bool controllerDone = SUCCEEDED(reqHr) && WaitEvent(cw->event, 15000);
    CloseHandle(cw->event);
    cw->event = nullptr;
    if (!controllerDone || FAILED(cw->hr) || !cw->controller)
    {
        error = controllerDone ? "隐藏 WebView2 控制器创建失败"
                               : "隐藏 WebView2 控制器创建超时";
        return false;
    }
    Microsoft::WRL::ComPtr<ICoreWebView2Controller> controller = cw->controller;
    cw->controller.Reset();

    // 2) 配置控制器：固定 640×360 的 1x 视口
    RECT bounds{0, 0, kCaptureWidth, kCaptureHeight};
    controller->put_Bounds(bounds);
    // 固定 1x 光栅化比例，保证 640×360 物理像素对应 640×360 CSS 像素（不受系统 200% 缩放影响）
    Microsoft::WRL::ComPtr<ICoreWebView2Controller3> controller3;
    if (SUCCEEDED(controller.As(&controller3)) && controller3)
    {
        controller3->put_ShouldDetectMonitorScaleChanges(FALSE);
        controller3->put_RasterizationScale(1.0);
    }
    controller->put_IsVisible(TRUE);

    Microsoft::WRL::ComPtr<ICoreWebView2> webview;
    if (FAILED(controller->get_CoreWebView2(&webview)) || !webview)
    {
        controller->Close();
        error = "获取隐藏 WebView2 失败";
        return false;
    }
    Microsoft::WRL::ComPtr<ICoreWebView2_3> webview3;
    if (FAILED(webview.As(&webview3)))
    {
        controller->Close();
        error = "WebView2 版本不支持虚拟主机映射";
        return false;
    }
    webview3->SetVirtualHostNameToFolderMapping(
        L"capture-pkg.local", request.packageRoot.c_str(),
        COREWEBVIEW2_HOST_RESOURCE_ACCESS_KIND_DENY_CORS);
    webview3->SetVirtualHostNameToFolderMapping(
        L"capture-ui.local", uiDir_.c_str(),
        COREWEBVIEW2_HOST_RESOURCE_ACCESS_KIND_DENY_CORS);

    // 3) 事件等待状态（shared_ptr 防止超时后回调访问悬空局部变量）
    struct NavWait
    {
        HANDLE event = nullptr;
        bool success = false;
    };
    auto nav = std::make_shared<NavWait>();
    nav->event = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    struct ReadyWait
    {
        HANDLE event = nullptr;
        bool ready = false;
    };
    auto ready = std::make_shared<ReadyWait>();
    ready->event = CreateEventW(nullptr, TRUE, FALSE, nullptr);

    EventRegistrationToken navToken{};
    EventRegistrationToken msgToken{};
    webview->add_NavigationCompleted(
        Microsoft::WRL::Callback<ICoreWebView2NavigationCompletedEventHandler>(
            [nav](ICoreWebView2*, ICoreWebView2NavigationCompletedEventArgs* args) -> HRESULT {
                BOOL ok = FALSE;
                if (args)
                {
                    args->get_IsSuccess(&ok);
                }
                nav->success = ok != FALSE;
                SetEvent(nav->event);
                return S_OK;
            })
            .Get(),
        &navToken);
    webview->add_WebMessageReceived(
        Microsoft::WRL::Callback<ICoreWebView2WebMessageReceivedEventHandler>(
            [ready](ICoreWebView2*, ICoreWebView2WebMessageReceivedEventArgs* args) -> HRESULT {
                LPWSTR json = nullptr;
                if (args && SUCCEEDED(args->get_WebMessageAsJson(&json)) && json)
                {
                    // 壁纸页面按 v2 协议上报 ready，或 capture.html 的 ready 消息
                    if (std::wstring_view(json).find(L"\"ready\"") != std::wstring_view::npos)
                    {
                        ready->ready = true;
                        SetEvent(ready->event);
                    }
                    CoTaskMemFree(json);
                }
                return S_OK;
            })
            .Get(),
        &msgToken);

    bool cleanedUp = false;
    auto cleanup = [&]() {
        if (cleanedUp)
        {
            return;
        }
        cleanedUp = true;
        if (webview && msgToken.value != 0)
        {
            webview->remove_WebMessageReceived(msgToken);
        }
        if (webview && navToken.value != 0)
        {
            webview->remove_NavigationCompleted(navToken);
        }
        if (controller)
        {
            controller->Close();
        }
        if (nav->event)
        {
            CloseHandle(nav->event);
            nav->event = nullptr;
        }
        if (ready->event)
        {
            CloseHandle(ready->event);
            ready->event = nullptr;
        }
    };

    // 4) 导航：web 直接加载入口页；video 通过 capture.html 的 <video> 显示首帧
    std::wstring url;
    if (request.type == L"video")
    {
        url = L"https://capture-ui.local/capture.html?entry=" + EncodeUrlPath(request.entry);
    }
    else
    {
        url = L"https://capture-pkg.local/" + EncodeUrlPath(request.entry);
    }
    const HRESULT navHr = webview->Navigate(url.c_str());
    const bool navDone = SUCCEEDED(navHr) && WaitEvent(nav->event, 15000);
    if (!navDone || !nav->success)
    {
        cleanup();
        error = navDone ? "壁纸页面加载失败（isSuccess=false）" : "壁纸页面加载超时";
        return false;
    }

    // 5) 等待页面画出内容：收到 ready 后少等一会；没收到就按固定延迟
    if (request.type == L"video")
    {
        WaitEvent(ready->event, 3000);
        SpinSleep(280);
    }
    else
    {
        const bool gotReady = WaitEvent(ready->event, 450);
        SpinSleep(gotReady ? 380 : 650);
    }

    // 6) 抓图
    struct CaptureWait
    {
        HANDLE event = nullptr;
        HRESULT hr = E_FAIL;
    };
    auto capw = std::make_shared<CaptureWait>();
    capw->event = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    Microsoft::WRL::ComPtr<IStream> stream;
    const HRESULT streamHr = CreateStreamOnHGlobal(nullptr, TRUE, &stream);
    if (FAILED(streamHr) || !stream)
    {
        CloseHandle(capw->event);
        cleanup();
        error = "创建抓图内存流失败";
        return false;
    }
    const HRESULT capHr = webview->CapturePreview(
        COREWEBVIEW2_CAPTURE_PREVIEW_IMAGE_FORMAT_JPEG, stream.Get(),
        Microsoft::WRL::Callback<ICoreWebView2CapturePreviewCompletedHandler>(
            [capw](HRESULT result) -> HRESULT {
                capw->hr = result;
                SetEvent(capw->event);
                return S_OK;
            })
            .Get());
    const bool capDone = SUCCEEDED(capHr) && WaitEvent(capw->event, 10000);
    const HRESULT capResult = capw->hr;
    CloseHandle(capw->event);
    capw->event = nullptr;

    // 抓完立即关闭隐藏控制器，释放 WebView2 渲染内存
    cleanup();
    if (!capDone || FAILED(capResult))
    {
        error = capDone ? std::format("CapturePreview 失败（hr=0x{:08X}）",
                                      static_cast<unsigned>(capResult))
                        : "CapturePreview 超时";
        return false;
    }

    LARGE_INTEGER zero{};
    stream->Seek(zero, STREAM_SEEK_SET, nullptr);
    return EncodeFromStream(stream.Get(), cacheFile, error);
}

}  // namespace mslwp::ui
