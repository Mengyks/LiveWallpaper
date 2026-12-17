// ============================================================================
//  Win32 窗口 + Direct3D 11 最小渲染
//
//  相比上一个版本的变化：
//    - 原来在 WM_PAINT 里用 GDI 的 FillRect 刷底色
//    - 现在用 D3D11：每帧 ClearRenderTargetView 清屏（颜色随时间变化）+ Present 上屏
//
//  主线只有 5 个东西：
//    Device（创建设备）→ DeviceContext（发命令）→ SwapChain（后台缓冲）
//    → RenderTargetView（可清屏的目标）→ Clear / Present
//
//  官方文档：
//    https://learn.microsoft.com/en-us/windows/win32/direct3d11/overviews-direct3d-11-devices-initialize
// ============================================================================

#ifndef UNICODE
#define UNICODE
#endif

#include <windows.h>
#include <d3d11.h>
#include <cmath>

// 告诉链接器自动链接 D3D11 和 DXGI 的导入库（相当于在 build.bat 里多写 d3d11.lib dxgi.lib）
#pragma comment(lib, "d3d11.lib")
#pragma comment(lib, "dxgi.lib")

// ---------------------------------------------------------------------------
//  D3D11 的四个核心对象。先存成全局变量，程序退出时在 CleanupD3D() 里释放。
// ---------------------------------------------------------------------------
static ID3D11Device*           g_device    = nullptr; // 设备：负责创建纹理、缓冲等资源
static ID3D11DeviceContext*    g_context   = nullptr; // 上下文：负责发“清屏 / 绘制”等命令
static IDXGISwapChain*         g_swapChain = nullptr; // 交换链：管理后台缓冲，Present 时交给屏幕
static ID3D11RenderTargetView* g_rtv       = nullptr; // 渲染目标视图：把后台缓冲包装成可绘制的目标

// 创建渲染目标视图（RTV），并把视口设置为整个客户区
static void CreateRenderTarget(UINT width, UINT height)
{
    // 1) 从交换链取出后台缓冲（它是一张 ID3D11Texture2D 纹理）
    ID3D11Texture2D* backBuffer = nullptr;
    g_swapChain->GetBuffer(0, IID_PPV_ARGS(&backBuffer));

    // 2) 创建 RTV：以后 ClearRenderTargetView / OMSetRenderTargets 都用它
    g_device->CreateRenderTargetView(backBuffer, nullptr, &g_rtv);

    // 3) RTV 内部已经引用了这张纹理，释放我们手里的引用即可
    backBuffer->Release();

    // 4) 视口：告诉光栅化阶段画面占多大区域（当前只是清屏，但提前设好；以后画三角形会用到）
    D3D11_VIEWPORT vp = {};
    vp.TopLeftX = 0;
    vp.TopLeftY = 0;
    vp.Width    = (float)width;
    vp.Height   = (float)height;
    vp.MinDepth = 0.0f;
    vp.MaxDepth = 1.0f;
    g_context->RSSetViewports(1, &vp);
}

// 只释放 RTV（窗口大小变化、重建交换链缓冲之前要先调用）
static void ReleaseRenderTarget()
{
    if (g_rtv)
    {
        g_rtv->Release();
        g_rtv = nullptr;
    }
}

// 初始化 D3D11：一次性创建设备、上下文和交换链
static bool InitD3D(HWND hwnd, UINT width, UINT height)
{
    // 交换链描述：给 D3D11CreateDeviceAndSwapChain 使用的结构体
    DXGI_SWAP_CHAIN_DESC sd = {};
    sd.BufferCount       = 1;                          // 1 个后台缓冲（最简写法）
    sd.BufferDesc.Width  = width;
    sd.BufferDesc.Height = height;
    sd.BufferDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM; // 每像素 32 位：8 位 R、G、B、A
    sd.BufferUsage       = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    sd.OutputWindow      = hwnd;                       // 画面输出到哪个窗口
    sd.SampleDesc.Count  = 1;                          // 不做多重采样
    sd.Windowed          = TRUE;
    sd.SwapEffect        = DXGI_SWAP_EFFECT_DISCARD;   // 最基础的呈现模式（blt 模型）

    D3D_FEATURE_LEVEL featureLevel = D3D_FEATURE_LEVEL_11_0;
    HRESULT hr = D3D11CreateDeviceAndSwapChain(
        nullptr,                    // nullptr = 使用默认显示适配器（由系统/驱动决定）
        D3D_DRIVER_TYPE_HARDWARE,   // 使用硬件 GPU
        nullptr,                    // 不使用软件光栅器
        0,                          // 创建标志：调试时可加 D3D11_CREATE_DEVICE_DEBUG
        nullptr, 0,                 // 特性等级列表留空 = 使用默认列表
        D3D11_SDK_VERSION,
        &sd,
        &g_swapChain,               // 输出：交换链
        &g_device,                  // 输出：设备
        &featureLevel,              // 输出：实际拿到的特性等级
        &g_context);                // 输出：立即执行上下文

    if (FAILED(hr))
    {
        return false;
    }

    CreateRenderTarget(width, height);
    return true;
}

// 每帧渲染：清屏成随时间变化的颜色，然后 Present 上屏
static void Render()
{
    // 用系统运行毫秒数做时间轴，每 8 秒循环一次（0.0 ~ 1.0）
    float t = (float)(GetTickCount64() % 8000) / 8000.0f;
    float angle = t * 6.2831853f; // 0 ~ 2π

    // 三个颜色通道相位各差 120°：颜色沿色环平滑循环（红→黄→绿→青→蓝→紫…）
    const float clearColor[4] = {
        0.5f + 0.5f * std::sin(angle),                 // R
        0.5f + 0.5f * std::sin(angle + 2.0943951f),    // G：+120°
        0.5f + 0.5f * std::sin(angle + 4.1887902f),    // B：+240°
        1.0f                                           // A：不透明
    };

    // 1) 绑定渲染目标：这一帧画到交换链的后台缓冲上
    g_context->OMSetRenderTargets(1, &g_rtv, nullptr);

    // 2) 清空后台缓冲（以前 FillRect 的工作，现在由 GPU 完成）
    g_context->ClearRenderTargetView(g_rtv, clearColor);

    // 3) 把后台缓冲呈现到窗口。参数 1 = 垂直同步（等显示器刷新，不撕裂、也不空转）
    g_swapChain->Present(1, 0);
}

// 窗口大小变化时：重建后台缓冲，保持画面尺寸与窗口一致
static void ResizeD3D(UINT width, UINT height)
{
    if (!g_swapChain || width == 0 || height == 0)
    {
        return; // 交换链还没建好，或窗口最小化（宽高为 0）时跳过
    }

    ReleaseRenderTarget(); // 旧 RTV 必须先释放，否则 ResizeBuffers 会失败
    g_swapChain->ResizeBuffers(0, width, height, DXGI_FORMAT_UNKNOWN, 0);
    CreateRenderTarget(width, height);
}

// 退出时释放所有 D3D11 对象
static void CleanupD3D()
{
    ReleaseRenderTarget();
    if (g_swapChain) { g_swapChain->Release(); g_swapChain = nullptr; }
    if (g_context)   { g_context->Release();   g_context = nullptr; }
    if (g_device)    { g_device->Release();    g_device = nullptr; }
}

LRESULT CALLBACK WindowProc(HWND hwnd, UINT uMsg, WPARAM wParam, LPARAM lParam);

int WINAPI wWinMain(HINSTANCE hInstance, HINSTANCE hPrevInstance, PWSTR pCmdLine, int nCmdShow)
{
    // Register the window class.
    const wchar_t CLASS_NAME[] = L"Sample Window Class";

    WNDCLASS wc = { };

    wc.lpfnWndProc   = WindowProc;
    wc.hInstance     = hInstance;
    wc.lpszClassName = CLASS_NAME;

    RegisterClass(&wc);

    // Create the window.
    HWND hwnd = CreateWindowEx(
        0,                              // Optional window styles.
        CLASS_NAME,                     // Window class
        L"Learn to Program Windows",    // Window text
        WS_OVERLAPPEDWINDOW,            // Window style

        // Size and position
        CW_USEDEFAULT, CW_USEDEFAULT, CW_USEDEFAULT, CW_USEDEFAULT,

        NULL,       // Parent window
        NULL,       // Menu
        hInstance,  // Instance handle
        NULL        // Additional application data
        );

    if (hwnd == NULL)
    {
        return 0;
    }

    ShowWindow(hwnd, nCmdShow);

    // 取出客户区（不含标题栏/边框）的实际宽高，作为交换链后台缓冲的尺寸
    RECT rc;
    GetClientRect(hwnd, &rc);
    UINT width  = (UINT)(rc.right - rc.left);
    UINT height = (UINT)(rc.bottom - rc.top);

    if (!InitD3D(hwnd, width, height))
    {
        MessageBoxW(hwnd, L"D3D11 初始化失败", L"Error", MB_OK | MB_ICONERROR);
        return 1;
    }

    // 每 16 毫秒触发一次 WM_TIMER，在 WM_TIMER 里调用 Render() 画下一帧
    // （约 60fps；Present(1,0) 还会按垂直同步节流。后面做连续动画时，这就是“渲染循环”的雏形）
    SetTimer(hwnd, 1, 16, nullptr);

    // Run the message loop.
    MSG msg = { };
    while (GetMessage(&msg, NULL, 0, 0) > 0)
    {
        TranslateMessage(&msg);
        DispatchMessage(&msg);
    }

    return 0;
}

LRESULT CALLBACK WindowProc(HWND hwnd, UINT uMsg, WPARAM wParam, LPARAM lParam)
{
    switch (uMsg)
    {
    case WM_DESTROY:
        KillTimer(hwnd, 1);
        CleanupD3D();          // 窗口销毁前释放 D3D11 对象
        PostQuitMessage(0);
        return 0;

    case WM_SIZE:
        // 窗口大小变化（包括最大化/还原）时，重建后台缓冲
        ResizeD3D(LOWORD(lParam), HIWORD(lParam));
        return 0;

    case WM_TIMER:
        // 定时器到点：渲染一帧（Clear + Present）
        Render();
        return 0;

    case WM_PAINT:
        {
            PAINTSTRUCT ps;
            HDC hdc = BeginPaint(hwnd, &ps);

            // 这里不再用 GDI 画任何东西：画面完全由 D3D11 的 Present 负责。
            // 保留 BeginPaint/EndPaint 只是告诉系统“WM_PAINT 已处理完”。

            EndPaint(hwnd, &ps);
        }
        return 0;

    }
    return DefWindowProc(hwnd, uMsg, wParam, lParam);
}
