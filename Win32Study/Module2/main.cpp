// ============================================================================
//  Phase 0：把 DirectComposition 窗口挂到桌面图标层下面
//
//  验收目标：
//    1. 壁纸在桌面图标下方可见（动画颜色，证明 DComp 画面被 DWM 真正合成）
//    2. Win+D（显示桌面）不消失
//    3. 多显示器：每个显示器一个独立窗口 + 独立交换链，按显示器矩形摆放
//    4. 资源管理器重启后自动恢复（检测到失效就重建窗口并重新挂载）
//
//  关键原理（Win11 24H2+ "raised desktop"，你的 26H2 就是这个结构）：
//    - Progman 带 WS_EX_NOREDIRECTIONBITMAP，没有 GDI 重定向表面
//    - SHELLDLL_DefView 是 Progman 的 WS_EX_LAYERED 子窗口（图标/文字层）
//    - 必须先给 Progman 发 0x052C 把桌面“升起”（raised）：否则 DefView 不透明、
//      自己画系统壁纸，Shell 也不会建子 WorkerW，我们的窗口会被盖住；
//      发完之后 Progman 子窗口顺序应为：SHELLDLL_DefView → 我们的窗口 → WorkerW（画系统壁纸）
//    - 我们的宿主窗口：WS_CHILD，SetParent 到 Progman，z 序插在 DefView 正下方
//    - WS_EX_LAYERED + alpha=255 必须在 SetParent 之前设置
//    - 画面不能走 GDI / OpenGL / 老式 blt 交换链，必须是
//      DirectComposition + flip 模型的组合交换链（CreateSwapChainForComposition）
//    - 老结构（Win10 ~ Win11 23H2）走经典 WorkerW 路径，代码保留了兼容分支
//
//  全局热键：
//    Ctrl+Alt+Q  退出程序
//    Ctrl+Alt+R  强制重新挂载（不用重启资源管理器也能测试恢复逻辑）
//
//  参考：
//    - Lively Wallpaper: src/Lively/Lively/Core/WinDesktopCore.cs
//    - FeatherWall: docs/architecture.md
// ============================================================================

#ifndef UNICODE
#define UNICODE
#endif

#include <windows.h>
#include <d3d11.h>
#include <dxgi1_2.h>
#include <dcomp.h>
#include <wrl/client.h>
#include <cmath>
#include <vector>

using Microsoft::WRL::ComPtr;   // 自动管理 COM 的 AddRef/Release（等价于之前手写的 Release）

#pragma comment(lib, "user32.lib")
#pragma comment(lib, "gdi32.lib")
#pragma comment(lib, "d3d11.lib")
#pragma comment(lib, "dxgi.lib")
#pragma comment(lib, "dcomp.lib")
#pragma comment(lib, "ole32.lib")

// ---------------------------------------------------------------------------
//  常量
// ---------------------------------------------------------------------------
static const wchar_t* kHostClass = L"LWPHostWindow";     // 每个显示器一个的壁纸宿主窗口
static const wchar_t* kCtrlClass = L"LWPController";     // 隐藏的顶层控制窗口（收广播/热键/定时器）

static const UINT_PTR kTimerRender   = 1;   // 16ms：渲染一帧
static const UINT_PTR kTimerWatchdog = 2;   // 500ms：检查挂载是否还有效
static const UINT     kHotkeyQuit     = 1;
static const UINT     kHotkeyReattach = 2;

// ---------------------------------------------------------------------------
//  全局状态
// ---------------------------------------------------------------------------
struct DisplaySlot
{
    RECT rect = {};                          // 显示器矩形（虚拟屏坐标，物理像素）
    HWND hwnd = nullptr;                     // 该显示器对应的宿主窗口（挂在桌面层下）
    ComPtr<IDXGISwapChain1> swapChain;       // 组合交换链（flip 模型）
    ComPtr<ID3D11RenderTargetView> rtv;      // 交换链后台缓冲的渲染目标视图
    ComPtr<IDCompositionTarget> target;      // 把 visual 树绑定到宿主窗口
    ComPtr<IDCompositionVisual> visual;      // 内容层：内容是这条交换链
};

static ComPtr<ID3D11Device>        g_device;     // D3D11 设备（所有显示器共用）
static ComPtr<ID3D11DeviceContext> g_context;    // 立即执行上下文
static ComPtr<IDXGIFactory2>       g_factory;    // 用来 CreateSwapChainForComposition
static ComPtr<IDCompositionDevice> g_dcomp;      // DirectComposition 设备（所有显示器共用）

static HWND g_ctrl = nullptr;                    // 控制窗口
static std::vector<DisplaySlot> g_displays;      // 每台显示器一个槽位
static UINT g_taskbarCreatedMsg = 0;             // RegisterWindowMessage(L"TaskbarCreated")
static bool g_raisedDesktop = false;             // 当前是否为 24H2+ 新结构
static HWND g_attachParent = nullptr;            // 当前挂载的父窗口（Progman 或 WorkerW）

// ---------------------------------------------------------------------------
//  小工具
// ---------------------------------------------------------------------------

// 释放某个槽位的渲染资源（幂等，可重复调用）
static void ReleaseSlotResources(DisplaySlot& d)
{
    d.visual.Reset();
    d.target.Reset();
    d.rtv.Reset();
    d.swapChain.Reset();
}

// 根据 HWND 找它在 g_displays 里的下标，找不到返回 -1
static int FindSlotByHwnd(HWND hwnd)
{
    for (size_t i = 0; i < g_displays.size(); ++i)
    {
        if (g_displays[i].hwnd == hwnd)
        {
            return (int)i;
        }
    }
    return -1;
}

// ---------------------------------------------------------------------------
//  每个显示器的宿主窗口过程
// ---------------------------------------------------------------------------
static LRESULT CALLBACK HostProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam)
{
    switch (msg)
    {
    case WM_ERASEBKGND:
        return 1;   // 不要 GDI 擦背景，画面完全由 DComp/Present 负责，避免闪烁

    case WM_DESTROY:
    {
        // 走到这里有三种情况：
        //   1) 我们自己重建/退出时 DestroyWindow
        //   2) 资源管理器重启 → Progman 被销毁 → 系统连带销毁作为子窗口的我们
        //   3) 程序被强制结束（不会走到这里）
        // 这里只清理这个窗口自己的 DComp/交换链资源并置空，绝不退出程序；
        // 重新挂载由看门狗定时器 / TaskbarCreated 广播负责。
        int idx = FindSlotByHwnd(hwnd);
        if (idx >= 0)
        {
            ReleaseSlotResources(g_displays[idx]);
            g_displays[idx].hwnd = nullptr;
        }
        return 0;
    }
    }
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

// ---------------------------------------------------------------------------
//  D3D11 / DXGI / DirectComposition 共享初始化
// ---------------------------------------------------------------------------
static bool InitGraphics()
{
    // 创建一个支持 BGRA 的 D3D11 硬件设备（BGRA 位是给 D2D/DComp 互通用的）
    D3D_FEATURE_LEVEL level = D3D_FEATURE_LEVEL_11_0;
    HRESULT hr = D3D11CreateDevice(
        nullptr,                    // 默认适配器
        D3D_DRIVER_TYPE_HARDWARE,   // 硬件 GPU
        nullptr,
        D3D11_CREATE_DEVICE_BGRA_SUPPORT,
        nullptr, 0,                 // 默认特性等级列表
        D3D11_SDK_VERSION,
        &g_device,
        &level,
        &g_context);
    if (FAILED(hr))
    {
        return false;
    }

    // 取设备的 DXGI 身份：创建交换链、创建 DComp 设备都需要它
    ComPtr<IDXGIDevice> dxgiDevice;
    if (FAILED(g_device.As(&dxgiDevice)))
    {
        return false;
    }

    // 从设备所在适配器拿到同一个 DXGI 工厂（保证交换链建在同一张显卡上）
    ComPtr<IDXGIAdapter> adapter;
    if (FAILED(dxgiDevice->GetAdapter(&adapter)))
    {
        return false;
    }
    if (FAILED(adapter->GetParent(IID_PPV_ARGS(&g_factory))))
    {
        return false;
    }

    // 创建 DirectComposition 设备：它负责创建 visual/target，以及 Commit()
    hr = DCompositionCreateDevice(dxgiDevice.Get(), IID_PPV_ARGS(&g_dcomp));
    return SUCCEEDED(hr);
}

// ---------------------------------------------------------------------------
//  桌面层探测：决定挂到哪个父窗口、插到什么位置
// ---------------------------------------------------------------------------
struct DesktopHost
{
    HWND parent = nullptr;   // 宿主窗口的父窗口
    HWND zAfter = nullptr;   // raised 结构：插到这个窗口（DefView）的正下方
    bool raised = false;     // true = Win11 24H2+ 新结构；false = 经典 WorkerW 结构
};

struct ClassicSearch
{
    HWND iconHost = nullptr;
    HWND defView = nullptr;
};

// EnumWindows 回调：找挂着 SHELLDLL_DefView 的顶层窗口
static BOOL CALLBACK EnumFindIconHost(HWND hwnd, LPARAM lp)
{
    HWND defView = FindWindowExW(hwnd, nullptr, L"SHELLDLL_DefView", nullptr);
    if (defView)
    {
        auto* s = reinterpret_cast<ClassicSearch*>(lp);
        s->iconHost = hwnd;
        s->defView = defView;
        return FALSE;   // 找到即停
    }
    return TRUE;
}

// 探测当前 Shell 使用哪种桌面结构。
// 返回 false 表示 Shell 还没准备好（例如资源管理器刚重启），调用方稍后重试。
static bool FindDesktopHost(DesktopHost& out)
{
    HWND progman = FindWindowW(L"Progman", nullptr);
    if (!progman)
    {
        return false;
    }

    // 特性检测（不要用 build 号判断）：Progman 有没有重定向表面
    const LONG_PTR exStyle = GetWindowLongPtrW(progman, GWL_EXSTYLE);
    const bool raised = (exStyle & WS_EX_NOREDIRECTIONBITMAP) != 0;

    if (raised)
    {
        // ---- Win11 24H2+（raised desktop）----
        // 关键一步：给 Progman 发 0x052C，让 Shell 把桌面“升起”（raised）。
        // 不发的后果（24H2 ~ 26H2 实测）：SHELLDLL_DefView 默认是“不透明”的，它自己画系统壁纸，
        // 会把插在它下面的任何窗口盖住；发完之后 Shell 才会创建子 WorkerW 来画系统壁纸，
        // DefView 变成只画图标+文字的透明层，我们的窗口才能露出来。
        DWORD_PTR result = 0;
        SendMessageTimeoutW(progman, 0x052C, 0, 0, SMTO_NORMAL, 1000, &result);

        // 等 Shell 把 WorkerW 建出来（通常几十毫秒内；没等到也继续，看门狗稍后会补）
        HWND worker = nullptr;
        for (int i = 0; i < 20 && !worker; ++i)
        {
            worker = FindWindowExW(progman, nullptr, L"WorkerW", nullptr);
            if (!worker)
            {
                Sleep(50);
            }
        }

        // Progman 没有 GDI 重定向表面，SHELLDLL_DefView 是它的 WS_EX_LAYERED 子窗口；
        // 我们作为 Progman 的 WS_CHILD 子窗口，插到 DefView 正下方（图标层的下面）。
        HWND defView = FindWindowExW(progman, nullptr, L"SHELLDLL_DefView", nullptr);
        if (!defView)
        {
            return false;   // Shell 还没建好 DefView，等下一轮
        }
        out.parent = progman;
        out.zAfter = defView;
        out.raised = true;
        return true;
    }

    // ---- 经典结构（Win10 ~ Win11 23H2）----
    // 1) 发未公开消息 0x052C：让 Progman 分裂出 WorkerW；
    //    图标所在的顶层窗口之后那个空 WorkerW 就是壁纸层。
    DWORD_PTR result = 0;
    SendMessageTimeoutW(progman, 0x052C, 0, 0, SMTO_NORMAL, 1000, &result);

    ClassicSearch found;
    EnumWindows(EnumFindIconHost, reinterpret_cast<LPARAM>(&found));
    if (!found.iconHost)
    {
        return false;
    }

    HWND worker = nullptr;
    if (found.iconHost != progman)
    {
        // 图标宿主顶层窗口之后的第一个顶层 WorkerW（没有 DefView 的那个）= 空壁纸层
        worker = FindWindowExW(nullptr, found.iconHost, L"WorkerW", nullptr);
    }
    if (!worker)
    {
        return false;
    }

    out.parent = worker;
    out.zAfter = nullptr;
    out.raised = false;
    return true;
}

// 按显示器矩形创建一个顶层弹窗，作为壁纸宿主（AttachWindow 会把它变成子窗口）
static HWND CreateHostWindow(const RECT& rect)
{
    return CreateWindowExW(
        WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW,   // 不抢焦点、不出现在 Alt-Tab
        kHostClass, L"",
        WS_POPUP,                              // 先按顶层弹窗创建，挂载时改 WS_CHILD
        rect.left, rect.top,
        rect.right - rect.left, rect.bottom - rect.top,
        nullptr, nullptr, GetModuleHandleW(nullptr), nullptr);
}

// 把宿主窗口挂到桌面层：改样式 → 设 layered（必须在 SetParent 之前）→ SetParent → 定位
static bool AttachWindow(const DesktopHost& host, DisplaySlot& d)
{
    // 1) 顶层弹窗 → 子窗口：去掉 WS_POPUP，加上 WS_CHILD
    LONG_PTR style = GetWindowLongPtrW(d.hwnd, GWL_STYLE);
    style &= ~(LONG_PTR)WS_POPUP;
    style |= WS_CHILD;
    SetWindowLongPtrW(d.hwnd, GWL_STYLE, style);

    if (host.raised)
    {
        // 2) 新结构要求：WS_EX_LAYERED 和 alpha=255 必须在 SetParent 之前设好，
        //    顺序反了样式会被静默丢掉（Lively 实测；FeatherWall 也确认了这一点）
        LONG_PTR exStyle = GetWindowLongPtrW(d.hwnd, GWL_EXSTYLE);
        exStyle |= WS_EX_LAYERED | WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW;
        SetWindowLongPtrW(d.hwnd, GWL_EXSTYLE, exStyle);
        SetLayeredWindowAttributes(d.hwnd, 0, 255, LWA_ALPHA);
    }

    // 3) 挂到桌面层的父窗口（新结构 = Progman，老结构 = WorkerW）
    SetParent(d.hwnd, host.parent);
    if (GetParent(d.hwnd) != host.parent)
    {
        return false;
    }

    // 4) 子窗口的坐标相对父窗口客户区：把显示器矩形换算成父窗口坐标
    POINT origin = { 0, 0 };
    ClientToScreen(host.parent, &origin);
    const int x = d.rect.left - origin.x;
    const int y = d.rect.top - origin.y;
    const int w = d.rect.right - d.rect.left;
    const int h = d.rect.bottom - d.rect.top;

    const UINT flags = SWP_NOACTIVATE | SWP_SHOWWINDOW | SWP_FRAMECHANGED;
    if (host.raised)
    {
        // 5) 新结构：插到 SHELLDLL_DefView 正下方（hWndInsertAfter = DefView）
        if (!SetWindowPos(d.hwnd, host.zAfter, x, y, w, h, flags))
        {
            return false;
        }
    }
    else
    {
        if (!SetWindowPos(d.hwnd, HWND_TOP, x, y, w, h, flags))
        {
            return false;
        }
    }
    return true;
}

// 这个 HWND 是不是我们自己的某个宿主窗口
static bool IsOurHostWindow(HWND hwnd)
{
    for (const auto& d : g_displays)
    {
        if (d.hwnd == hwnd)
        {
            return true;
        }
    }
    return false;
}

// 修复/保持 raised 结构下的 z 序（挂载后调用一次；看门狗每 500ms 也会调）：
//   期望的 Progman 子窗口顺序（从上到下）：
//     SHELLDLL_DefView  →  我们的宿主窗口  →  Shell 的 WorkerW（画系统壁纸）
//
// 为什么需要反复修：
//   - 换系统壁纸、幻灯片动画、切换虚拟桌面等，Shell 会销毁/重建 WorkerW，
//     重建出来的 WorkerW 可能插到我们上面，甚至让桌面短暂退出 raised 状态
//   - 各种时序下 z 序也可能错位
// 这个函数只在顺序不对时才动窗口，顺序正常时什么都不做，不会闪烁。
static void EnsureDesktopZOrder()
{
    if (!g_raisedDesktop)
    {
        return;   // 经典结构不归这里管
    }
    HWND progman = FindWindowW(L"Progman", nullptr);
    if (!progman)
    {
        return;
    }
    HWND defView = FindWindowExW(progman, nullptr, L"SHELLDLL_DefView", nullptr);
    if (!defView)
    {
        return;
    }

    // 1) 检查 DefView 的正下方第一个兄弟是不是我们的宿主窗口。
    //    不是（比如被 Shell 新插入的 WorkerW 顶下去了）就全部重新插回 DefView 正下方。
    HWND belowDefView = GetWindow(defView, GW_HWNDNEXT);
    if (!IsOurHostWindow(belowDefView))
    {
        for (auto& d : g_displays)
        {
            if (d.hwnd && IsWindow(d.hwnd))
            {
                // hWndInsertAfter = DefView：插入到 DefView 的“后面”，也就是 z 序它的正下方
                SetWindowPos(d.hwnd, defView, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
            }
        }
    }

    // 2) 检查 Shell 的 WorkerW：
    //    如果它不见了，说明桌面退出了 raised 状态（例如系统壁纸刚被换掉）→ 再发一次 0x052C
    HWND workers[8];
    int workerCount = 0;
    for (HWND w = FindWindowExW(progman, nullptr, L"WorkerW", nullptr);
         w && workerCount < 8;
         w = FindWindowExW(progman, w, L"WorkerW", nullptr))
    {
        workers[workerCount++] = w;
    }
    if (workerCount == 0)
    {
        DWORD_PTR result = 0;
        SendMessageTimeoutW(progman, 0x052C, 0, 0, SMTO_NORMAL, 1000, &result);
        for (HWND w = FindWindowExW(progman, nullptr, L"WorkerW", nullptr);
             w && workerCount < 8;
             w = FindWindowExW(progman, w, L"WorkerW", nullptr))
        {
            workers[workerCount++] = w;
        }
    }

    // 3) 找出 DefView 之后的最后一个子窗口（z 序最底的那个）
    HWND last = defView;
    while (true)
    {
        HWND next = GetWindow(last, GW_HWNDNEXT);
        if (!next)
        {
            break;
        }
        last = next;
    }

    // 4) 只要最底下不是 WorkerW（或存在多个 WorkerW），就把它们全部压到最底
    const bool needPush = (workerCount > 1) || (workerCount == 1 && workers[0] != last);
    if (needPush)
    {
        // 先收集再移动，避免边遍历边改 z 序造成顺序混乱
        for (int i = 0; i < workerCount; ++i)
        {
            SetWindowPos(workers[i], HWND_BOTTOM, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
        }
    }
}

// ---------------------------------------------------------------------------
//  为一个显示器创建组合交换链 + DComp visual
// ---------------------------------------------------------------------------
static bool CreateGraphicsForSlot(DisplaySlot& d)
{
    const UINT w = (UINT)(d.rect.right - d.rect.left);
    const UINT h = (UINT)(d.rect.bottom - d.rect.top);

    DXGI_SWAP_CHAIN_DESC1 desc = {};
    desc.Width              = w;
    desc.Height             = h;
    desc.Format             = DXGI_FORMAT_B8G8R8A8_UNORM;       // 32 位 BGRA
    desc.BufferUsage        = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    desc.SwapEffect         = DXGI_SWAP_EFFECT_FLIP_SEQUENTIAL; // 组合交换链只支持 flip-sequential
    desc.BufferCount        = 2;                                // flip 至少 2 个缓冲
    desc.SampleDesc.Count   = 1;                                // flip 不支持 MSAA
    desc.AlphaMode          = DXGI_ALPHA_MODE_PREMULTIPLIED;    // flip 只支持预乘 alpha
    desc.Scaling            = DXGI_SCALING_STRETCH;

    // 无窗口的“组合交换链”：不绑 HWND、不会自己显示，要交给 DComp 的 visual 才能上屏
    HRESULT hr = g_factory->CreateSwapChainForComposition(g_device.Get(), &desc, nullptr, &d.swapChain);
    if (FAILED(hr))
    {
        return false;
    }

    // 取后台缓冲，建 RTV（每帧 ClearRenderTargetView 用）
    ComPtr<ID3D11Texture2D> backBuffer;
    hr = d.swapChain->GetBuffer(0, IID_PPV_ARGS(&backBuffer));
    if (FAILED(hr))
    {
        return false;
    }
    hr = g_device->CreateRenderTargetView(backBuffer.Get(), nullptr, &d.rtv);
    if (FAILED(hr))
    {
        return false;
    }

    // DComp 三步：target 绑窗口 → visual 内容设为交换链 → 设为根节点
    // topmost = TRUE：visual 树画在窗口自绘内容和子窗口之上
    hr = g_dcomp->CreateTargetForHwnd(d.hwnd, TRUE, &d.target);
    if (FAILED(hr))
    {
        return false;
    }
    hr = g_dcomp->CreateVisual(&d.visual);
    if (FAILED(hr))
    {
        return false;
    }
    hr = d.visual->SetContent(d.swapChain.Get());
    if (FAILED(hr))
    {
        return false;
    }
    hr = d.target->SetRoot(d.visual.Get());
    if (FAILED(hr))
    {
        return false;
    }
    return true;
}

// ---------------------------------------------------------------------------
//  枚举显示器（拿每个显示器的完整矩形，物理像素）
// ---------------------------------------------------------------------------
static BOOL CALLBACK EnumMonitorProc(HMONITOR monitor, HDC, LPRECT, LPARAM lp)
{
    MONITORINFO mi = {};
    mi.cbSize = sizeof(mi);
    if (GetMonitorInfoW(monitor, &mi))
    {
        auto* rects = reinterpret_cast<std::vector<RECT>*>(lp);
        rects->push_back(mi.rcMonitor);   // rcMonitor = 整台显示器（不是工作区）
    }
    return TRUE;
}

// ---------------------------------------------------------------------------
//  拆掉所有壁纸窗口（重建或退出时调用）
// ---------------------------------------------------------------------------
static void TeardownDisplays()
{
    // DestroyWindow 会同步触发 HostProc 的 WM_DESTROY（那里清理资源并置空 hwnd）
    for (auto& d : g_displays)
    {
        if (d.hwnd && IsWindow(d.hwnd))
        {
            DestroyWindow(d.hwnd);
        }
        ReleaseSlotResources(d);   // 兜底再清一次（幂等）
        d.hwnd = nullptr;
    }
    g_displays.clear();
}

// ---------------------------------------------------------------------------
//  建立/重建全部壁纸窗口。失败返回 false（例如 Shell 正在重启），由看门狗重试。
// ---------------------------------------------------------------------------
static bool SetupDesktop()
{
    DesktopHost host = {};
    if (!FindDesktopHost(host))
    {
        return false;
    }

    std::vector<RECT> monitors;
    EnumDisplayMonitors(nullptr, nullptr, EnumMonitorProc, reinterpret_cast<LPARAM>(&monitors));
    if (monitors.empty())
    {
        return false;
    }

    g_raisedDesktop = host.raised;
    g_attachParent = host.parent;
    g_displays.resize(monitors.size());

    bool ok = true;
    for (size_t i = 0; i < monitors.size() && ok; ++i)
    {
        DisplaySlot& d = g_displays[i];
        d.rect = monitors[i];

        // 1) 建宿主窗口（先隐藏）
        d.hwnd = CreateHostWindow(d.rect);
        if (!d.hwnd)
        {
            ok = false;
            break;
        }

        // 2) 挂到桌面层（改样式 + SetParent + 定位）
        if (!AttachWindow(host, d))
        {
            ok = false;
            break;
        }

        // 3) 建组合交换链 + DComp visual
        if (!CreateGraphicsForSlot(d))
        {
            ok = false;
            break;
        }
    }

    if (!ok)
    {
        TeardownDisplays();
        return false;
    }

    // 所有 visual 建好后提交一次即可；之后树不变就不用再 Commit
    g_dcomp->Commit();

    // 新结构：确认 z 序 = DefView → 我们的窗口 → WorkerW（把 WorkerW 压到最底下）
    EnsureDesktopZOrder();

    return true;
}

static void RebuildDesktop()
{
    TeardownDisplays();
    // 如果 Shell 还没准备好会失败，看门狗每 500ms 继续调用，直到成功
    SetupDesktop();
}

// ---------------------------------------------------------------------------
//  看门狗：检查当前挂载是否还有效（资源管理器重启、窗口被销毁、被挪走…）
// ---------------------------------------------------------------------------
static bool DesktopStillValid()
{
    if (g_displays.empty())
    {
        return false;
    }
    HWND progman = FindWindowW(L"Progman", nullptr);
    if (!progman || !g_attachParent || !IsWindow(g_attachParent))
    {
        return false;
    }
    for (const auto& d : g_displays)
    {
        if (!d.hwnd || !IsWindow(d.hwnd))
        {
            return false;
        }
        if (GetParent(d.hwnd) != g_attachParent)
        {
            return false;   // 被重新设置过父窗口，说明 Shell 结构变了
        }
        if (!IsWindowVisible(d.hwnd) || !d.swapChain || !d.rtv)
        {
            return false;
        }
    }
    if (g_raisedDesktop)
    {
        // 新结构：父窗口必须还是 Progman，而且 DefView 还挂在上面
        if (g_attachParent != progman)
        {
            return false;
        }
        if (!FindWindowExW(progman, nullptr, L"SHELLDLL_DefView", nullptr))
        {
            return false;
        }
    }
    return true;
}

// ---------------------------------------------------------------------------
//  渲染一帧：每台显示器清屏成随时间变化的颜色 + Present
// ---------------------------------------------------------------------------
static void RenderFrame()
{
    if (!g_context || g_displays.empty())
    {
        return;
    }

    // 8 秒一个颜色循环
    const float t = (float)(GetTickCount64() % 8000) / 8000.0f;

    for (size_t i = 0; i < g_displays.size(); ++i)
    {
        DisplaySlot& d = g_displays[i];
        if (!d.swapChain || !d.rtv)
        {
            continue;
        }

        // 每台显示器相位错开 60°，多屏时能一眼看出是各自独立的壁纸窗口
        const float angle = t * 6.2831853f + (float)i * 1.0471976f;
        const float clearColor[4] = {
            0.5f + 0.5f * std::sin(angle),                 // R
            0.5f + 0.5f * std::sin(angle + 2.0943951f),    // G：+120°
            0.5f + 0.5f * std::sin(angle + 4.1887902f),    // B：+240°
            1.0f                                           // A：不透明
        };

        D3D11_VIEWPORT vp = {};
        vp.Width = (float)(d.rect.right - d.rect.left);
        vp.Height = (float)(d.rect.bottom - d.rect.top);
        vp.MaxDepth = 1.0f;
        g_context->RSSetViewports(1, &vp);

        g_context->OMSetRenderTargets(1, d.rtv.GetAddressOf(), nullptr);
        g_context->ClearRenderTargetView(d.rtv.Get(), clearColor);

        // 组合交换链的 Present：把后台缓冲交给 DWM，由它合成到屏幕
        d.swapChain->Present(1, 0);
    }
}

// ---------------------------------------------------------------------------
//  控制窗口过程：收 TaskbarCreated 广播、热键、定时器、显示设置变化
// ---------------------------------------------------------------------------
static LRESULT CALLBACK CtrlProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam)
{
    // Explorer 重启后会广播 "TaskbarCreated"：Shell 的窗口全部换新，重建壁纸
    if (g_taskbarCreatedMsg != 0 && msg == g_taskbarCreatedMsg)
    {
        RebuildDesktop();
        return 0;
    }

    switch (msg)
    {
    case WM_HOTKEY:
        if (wParam == kHotkeyQuit)
        {
            DestroyWindow(hwnd);       // 销毁控制窗口 → 消息循环收到 WM_QUIT
        }
        else if (wParam == kHotkeyReattach)
        {
            RebuildDesktop();          // 手动触发重新挂载（验收/调试用）
        }
        return 0;

    case WM_TIMER:
        if (wParam == kTimerRender)
        {
            RenderFrame();             // 16ms：渲染下一帧
        }
        else if (wParam == kTimerWatchdog)
        {
            // 500ms：发现挂载失效就重建（重建时 Shell 没起好会失败，下一 tick 再试）；
            // 没失效也检查一下 z 序（换壁纸 / 幻灯片 / 虚拟桌面切换后 Shell 可能重建 WorkerW）
            if (!DesktopStillValid())
            {
                RebuildDesktop();
            }
            else
            {
                EnsureDesktopZOrder();
            }
        }
        return 0;

    case WM_DISPLAYCHANGE:
        // 分辨率 / 显示器拓扑变化：按新的显示器列表重建
        RebuildDesktop();
        return 0;

    case WM_CLOSE:
        DestroyWindow(hwnd);
        return 0;

    case WM_DESTROY:
        PostQuitMessage(0);
        return 0;
    }
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

// ---------------------------------------------------------------------------
//  入口
// ---------------------------------------------------------------------------
int WINAPI wWinMain(HINSTANCE hInstance, HINSTANCE, PWSTR, int)
{
    // Per-Monitor V2 DPI 感知：保证显示器矩形、窗口尺寸都是物理像素（DComp 也按物理像素合成）
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);

    // 初始化 COM（DComp/DXGI 用得着；对普通 Win32 进程无害）
    CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);

    // 注册两个窗口类：控制窗口 + 宿主窗口
    WNDCLASSW wc = {};
    wc.lpfnWndProc   = CtrlProc;
    wc.hInstance     = hInstance;
    wc.lpszClassName = kCtrlClass;
    RegisterClassW(&wc);

    WNDCLASSW hc = {};
    hc.lpfnWndProc   = HostProc;
    hc.hInstance     = hInstance;
    hc.lpszClassName = kHostClass;
    hc.hCursor       = LoadCursorW(nullptr, IDC_ARROW);
    RegisterClassW(&hc);

    if (!InitGraphics())
    {
        MessageBoxW(nullptr, L"Direct3D / DirectComposition 初始化失败", L"LiveWallpaper", MB_OK | MB_ICONERROR);
        CoUninitialize();
        return 1;
    }

    g_taskbarCreatedMsg = RegisterWindowMessageW(L"TaskbarCreated");

    // 控制窗口：隐藏的顶层窗口。
    // 必须是顶层窗口——HWND_MESSAGE 消息窗口收不到 TaskbarCreated 广播。
    g_ctrl = CreateWindowExW(
        WS_EX_TOOLWINDOW,
        kCtrlClass, L"LiveWallpaperController",
        WS_OVERLAPPED,                      // 不带 WS_VISIBLE，所以不会显示
        0, 0, 0, 0,
        nullptr, nullptr, hInstance, nullptr);
    if (!g_ctrl)
    {
        CoUninitialize();
        return 1;
    }

    // 全局热键
    RegisterHotKey(g_ctrl, kHotkeyQuit,     MOD_CONTROL | MOD_ALT | MOD_NOREPEAT, 'Q');
    RegisterHotKey(g_ctrl, kHotkeyReattach, MOD_CONTROL | MOD_ALT | MOD_NOREPEAT, 'R');

    // 渲染定时器 16ms；看门狗定时器 500ms
    SetTimer(g_ctrl, kTimerRender, 16, nullptr);
    SetTimer(g_ctrl, kTimerWatchdog, 500, nullptr);

    // 第一次尝试挂载
    RebuildDesktop();

    // 消息循环
    MSG msg = {};
    while (GetMessageW(&msg, nullptr, 0, 0) > 0)
    {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }

    // 退出清理：销毁宿主窗口（桌面恢复原样）→ 释放图形对象
    TeardownDisplays();
    UnregisterHotKey(g_ctrl, kHotkeyQuit);
    UnregisterHotKey(g_ctrl, kHotkeyReattach);
    g_dcomp.Reset();
    g_factory.Reset();
    g_context.Reset();
    g_device.Reset();
    CoUninitialize();
    return 0;
}
