// ============================================================================
//  host/desktop_layer 实现
//
//  阅读顺序建议：
//    FindDesktopHost → CreateHostWindow → AttachWindow → Setup
//    → StillValid → EnsureZOrder → HostProc（WM_DESTROY 回调）
//
//  核心概念速记：
//    - 【z 序方向】GetWindow(hwnd, GW_HWNDNEXT) = 往下找（被盖住的方向）；
//      SetWindowPos(hwnd, ref, ...) = 插到 ref 的后面 = ref 的下方。
//    - 【顺序死规定】raised 结构下必须：
//        1. 先 CreateWindowEx(WS_POPUP) 创建窗口
//        2. 改样式：去掉 WS_POPUP，加上 WS_CHILD
//        3. 加 WS_EX_LAYERED | WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW
//        4. SetLayeredWindowAttributes(hwnd, 0, 255, LWA_ALPHA)
//        5. 然后才能 SetParent(hwnd, progman)（顺序反了系统会静默丢掉 layered 样式）
//        6. SetWindowPos(hwnd, defView, ...) 插到 DefView 正下方
//        7. 把 WorkerW 压到最底（EnsureZOrder）
//    - 【为什么要有看门狗】换系统壁纸、幻灯片、虚拟桌面等会让 Shell 销毁/重建 WorkerW，
//      甚至短暂打乱子窗口顺序，所以每 500ms 要检查并修复一次。
// ============================================================================

#include "host/desktop_layer.h"

#include "common/log.h"

#include <utility>

namespace lwp::host {
namespace {

constexpr wchar_t kHostClassName[] = L"LWPHostWindow";

// 经典结构（Win10~23H2）查找用：记录挂着 DefView 的顶层窗口及其 DefView
struct ClassicSearch
{
    HWND iconHost = nullptr;  // 挂着 SHELLDLL_DefView 的顶层窗口（通常是 Progman）
    HWND defView = nullptr;   // 那个 SHELLDLL_DefView 子窗口
};

// EnumWindows 回调：找挂着 SHELLDLL_DefView 的顶层窗口（经典分支用）
BOOL CALLBACK EnumFindIconHost(HWND hwnd, LPARAM lp)
{
    HWND defView = FindWindowExW(hwnd, nullptr, L"SHELLDLL_DefView", nullptr);
    if (defView)
    {
        auto* s = reinterpret_cast<ClassicSearch*>(lp);
        s->iconHost = hwnd;
        s->defView = defView;
        return FALSE;  // 找到即停（EnumWindows 约定返回 FALSE 停止枚举）
    }
    return TRUE;
}

// EnumDisplayMonitors 回调：收集每台显示器的完整矩形（rcMonitor，不是 rcWork 工作区）
BOOL CALLBACK EnumMonitorProc(HMONITOR monitor, HDC, LPRECT, LPARAM lp)
{
    MONITORINFO mi = {};
    mi.cbSize = sizeof(mi);
    if (GetMonitorInfoW(monitor, &mi))
    {
        auto* rects = reinterpret_cast<std::vector<RECT>*>(lp);
        rects->push_back(mi.rcMonitor);  // rcMonitor = 整台显示器（不是工作区）
    }
    return TRUE;  // 继续枚举下一台显示器
}

}  // namespace

bool EnumerateMonitors(std::vector<RECT>& monitors)
{
    monitors.clear();
    EnumDisplayMonitors(nullptr, nullptr, EnumMonitorProc, reinterpret_cast<LPARAM>(&monitors));
    return !monitors.empty();
}

DesktopLayer::DesktopLayer(HINSTANCE instance, HostDestroyedCallback onDestroyed)
    : instance_(instance), onDestroyed_(std::move(onDestroyed))
{
}

DesktopLayer::~DesktopLayer()
{
    Teardown();   // 兜底：确保不残留宿主窗口
    Shutdown();   // 注销窗口类
}

bool DesktopLayer::Initialize()
{
    if (classRegistered_)
    {
        return true;  // 幂等
    }

    // 注册宿主窗口类：消息处理函数是 HostProc
    WNDCLASSEXW wc = {};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = HostProc;
    wc.hInstance = instance_;
    wc.lpszClassName = kHostClassName;
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    if (!RegisterClassExW(&wc))
    {
        const DWORD err = GetLastError();
        if (err != ERROR_CLASS_ALREADY_EXISTS)
        {
            log::Error("注册宿主窗口类失败：GetLastError={}", err);
            return false;
        }
    }
    classRegistered_ = true;
    return true;
}

void DesktopLayer::Shutdown()
{
    if (classRegistered_ && instance_)
    {
        UnregisterClassW(kHostClassName, instance_);
        classRegistered_ = false;
    }
}

// 宿主窗口过程。关键点：
//   - WM_NCCREATE 时把创建参数里的 DesktopLayer* 存到窗口的 GWLP_USERDATA，
//     之后窗口消息里就能拿回对象指针（否则静态回调函数不知道是哪个实例）
//   - WM_ERASEBKGND 返回 1：不让 GDI 擦背景（画面完全由 DComp/WebView2 负责，避免闪烁）
//   - WM_DESTROY 时通知对象：清空槽位 + 若为外部销毁则回调上层
LRESULT CALLBACK DesktopLayer::HostProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam)
{
    if (msg == WM_NCCREATE)
    {
        // CREATESTRUCTW::lpCreateParams 就是 CreateHostWindow 里传进来的 `this`
        auto* cs = reinterpret_cast<CREATESTRUCTW*>(lParam);
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(cs->lpCreateParams));
        return DefWindowProcW(hwnd, msg, wParam, lParam);
    }

    switch (msg)
    {
    case WM_ERASEBKGND:
        return 1;  // 不要 GDI 擦背景，画面完全由 DComp/Present 负责，避免闪烁

    case WM_DESTROY:
    {
        // 走到这里有三种情况：
        //   1) 我们自己 Teardown() 时 DestroyWindow
        //   2) Explorer 重启 → Progman 被销毁 → 系统连带销毁作为子窗口的我们
        //   3) 进程退出（系统统一销毁）
        // 这里只清理槽位并通知上层，绝不退出程序；重建由 App 的看门狗负责。
        auto* self = reinterpret_cast<DesktopLayer*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
        if (self)
        {
            self->OnHostDestroyed(hwnd);
        }
        return 0;
    }
    }
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

void DesktopLayer::OnHostDestroyed(HWND hwnd)
{
    // 1) 把自己从槽位表里摘掉（置 nullptr，保持与 monitors_ 下标对齐）
    for (HWND& w : windows_)
    {
        if (w == hwnd)
        {
            w = nullptr;
            break;
        }
    }

    // 2) 只有“外部销毁”才回调；自己 Teardown 时 tearingDown_=true，不回调
    if (!tearingDown_ && onDestroyed_)
    {
        onDestroyed_(hwnd);
    }
}

bool DesktopLayer::IsProgmanRaised(HWND progman)
{
    // 特性检测而不是判断 build 号：
    //   Win11 24H2+ 的 Progman 带 WS_EX_NOREDIRECTIONBITMAP（没有 GDI 重定向表面）
    return (GetWindowLongPtrW(progman, GWL_EXSTYLE) & WS_EX_NOREDIRECTIONBITMAP) != 0;
}

bool DesktopLayer::FindDesktopHost(DesktopHost& out)
{
    HWND progman = FindWindowW(L"Progman", nullptr);
    if (!progman)
    {
        return false;  // Shell 还没起来（比如 Explorer 正在重启）
    }

    // 特性检测（不要用 build 号判断）：Progman 有没有重定向表面
    if (IsProgmanRaised(progman))
    {
        // ---- Win11 24H2+（raised desktop）----
        // 关键一步：给 Progman 发 0x052C，让 Shell 把桌面“升起”。
        // 不发的话 DefView 默认是不透明的、自己画系统壁纸，会把插在它下面的任何窗口盖住；
        // 发完之后 Shell 才创建子 WorkerW 来画系统壁纸，DefView 变成只画图标的透明层。
        DWORD_PTR result = 0;
        SendMessageTimeoutW(progman, 0x052C, 0, 0, SMTO_NORMAL, 1000, &result);

        // 等 Shell 把 WorkerW 建出来（通常几十毫秒内；没等到也继续，看门狗稍后会补）
        HWND worker = nullptr;
        for (int i = 0; i < 20 && !worker; ++i)
        {
            worker = FindWindowExW(progman, nullptr, L"WorkerW", nullptr);
            if (!worker)
            {
                Sleep(50);  // 最多等 20×50ms = 1s
            }
        }

        HWND defView = FindWindowExW(progman, nullptr, L"SHELLDLL_DefView", nullptr);
        if (!defView)
        {
            return false;  // Shell 还没建好 DefView，等下一轮看门狗重试
        }

        // 返回挂载信息：父窗口 = Progman，插到 DefView 正下方
        out.parent = progman;
        out.zAfter = defView;
        out.raised = true;
        return true;
    }

    // ---- 经典结构（Win10 ~ Win11 23H2，本机未实测）----
    // 1) 发 0x052C 让 Progman 分裂出顶层 WorkerW；
    // 2) 枚举所有顶层窗口，找到挂着 SHELLDLL_DefView 的那个（图标宿主）；
    // 3) 在它之后的顶层 WorkerW（没有 DefView 的那个）就是“空壁纸层”，把宿主窗口挂进去。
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
        // 图标宿主顶层窗口之后的第一个顶层 WorkerW = 空壁纸层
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

HWND DesktopLayer::CreateHostWindow(const RECT& rect)
{
    // 先按顶层弹窗创建（WS_POPUP），AttachWindow 里再改成子窗口。
    // 纵向参数为显示器物理像素矩形；lpParam 传 this，供 HostProc 在 WM_NCCREATE 取回。
    return CreateWindowExW(
        WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW,  // 不抢焦点、不出现在 Alt-Tab
        kHostClassName, L"",
        WS_POPUP,  // 先按顶层弹窗创建，挂载时改 WS_CHILD
        rect.left, rect.top,
        rect.right - rect.left, rect.bottom - rect.top,
        nullptr, nullptr, instance_, this);
}

bool DesktopLayer::AttachWindow(const DesktopHost& host, HWND hwnd, const RECT& rect)
{
    // 1) 顶层弹窗 → 子窗口：去掉 WS_POPUP，加上 WS_CHILD
    LONG_PTR style = GetWindowLongPtrW(hwnd, GWL_STYLE);
    style &= ~static_cast<LONG_PTR>(WS_POPUP);
    style |= WS_CHILD;
    SetWindowLongPtrW(hwnd, GWL_STYLE, style);

    if (host.raised)
    {
        // 2) 新结构要求：WS_EX_LAYERED 和 alpha=255 必须在 SetParent 之前设好，
        //    顺序反了样式会被静默丢掉（这是 24H2+ 的实测坑）
        LONG_PTR exStyle = GetWindowLongPtrW(hwnd, GWL_EXSTYLE);
        exStyle |= WS_EX_LAYERED | WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW;
        SetWindowLongPtrW(hwnd, GWL_EXSTYLE, exStyle);
        SetLayeredWindowAttributes(hwnd, 0, 255, LWA_ALPHA);
    }

    // 3) 挂到桌面层的父窗口（新结构 = Progman，经典结构 = WorkerW）
    SetParent(hwnd, host.parent);
    if (GetParent(hwnd) != host.parent)
    {
        log::Error("挂载宿主窗口失败（SetParent）：GetLastError={}", GetLastError());
        return false;
    }

    // 4) 子窗口坐标是相对父窗口客户区的：把显示器矩形（虚拟屏坐标）换算成父窗口坐标
    POINT origin = { 0, 0 };
    ClientToScreen(host.parent, &origin);
    const int x = rect.left - origin.x;
    const int y = rect.top - origin.y;
    const int w = rect.right - rect.left;
    const int h = rect.bottom - rect.top;

    // 5) 定位并设置 z 序（子窗口必须可见，否则壁纸不会显示）：
    //    raised：hWndInsertAfter = DefView，意思是“插到 DefView 后面”= DefView 正下方；
    //    经典：放到父窗口 z 序最上面。
    //    SWP_FRAMECHANGED 让前面改过的窗口样式立即生效。
    const UINT flags = SWP_NOACTIVATE | SWP_SHOWWINDOW | SWP_FRAMECHANGED;
    const HWND insertAfter = host.raised ? host.zAfter : HWND_TOP;
    if (!SetWindowPos(hwnd, insertAfter, x, y, w, h, flags))
    {
        log::Error("挂载宿主窗口失败（SetWindowPos）：GetLastError={}", GetLastError());
        return false;
    }
    return true;
}

bool DesktopLayer::IsOurHostWindow(HWND hwnd) const
{
    if (!hwnd)
    {
        return false;
    }
    for (HWND w : windows_)
    {
        if (w == hwnd)
        {
            return true;
        }
    }
    return false;
}

bool DesktopLayer::Setup(const std::vector<RECT>& monitors)
{
    Teardown();  // 清掉上次残留（幂等）

    if (monitors.empty())
    {
        return false;
    }

    // 1) 探测桌面结构，确定挂到哪个父窗口、插到什么位置
    DesktopHost host;
    if (!FindDesktopHost(host))
    {
        return false;  // Shell 尚未就绪，交给看门狗稍后重试
    }

    attachParent_ = host.parent;
    raised_ = host.raised;
    monitors_ = monitors;
    windows_.assign(monitors.size(), nullptr);

    // 2) 每台显示器建一个宿主窗口并挂载；任何一台失败就整体回滚
    bool ok = true;
    for (size_t i = 0; i < monitors.size(); ++i)
    {
        HWND hwnd = CreateHostWindow(monitors[i]);
        if (!hwnd)
        {
            log::Error("创建宿主窗口失败：monitor={}，GetLastError={}", i, GetLastError());
            ok = false;
            break;
        }
        windows_[i] = hwnd;

        if (!AttachWindow(host, hwnd, monitors[i]))
        {
            log::Error("挂载宿主窗口失败：monitor={}", i);
            ok = false;
            break;
        }
    }

    if (!ok)
    {
        Teardown();  // 完整回滚，不留半挂载窗口
        return false;
    }

    // 3) 挂好后确认一遍 z 序（把 Shell 的 WorkerW 压到最底）
    EnsureZOrder();
    return true;
}

void DesktopLayer::Teardown()
{
    // tearingDown_=true 期间 HostProc 的 WM_DESTROY 不会回调上层（这是主动清理）
    tearingDown_ = true;
    for (HWND hwnd : windows_)
    {
        if (hwnd && IsWindow(hwnd))
        {
            DestroyWindow(hwnd);  // 同步触发 HostProc 的 WM_DESTROY
        }
    }
    tearingDown_ = false;

    // 清空所有状态，确保下次 Setup 从干净状态开始
    windows_.clear();
    monitors_.clear();
    attachParent_ = nullptr;
    raised_ = false;
    zOrderWarned_ = false;
    workerLostWarned_ = false;
}

bool DesktopLayer::StillValid() const
{
    if (windows_.empty() || windows_.size() != monitors_.size())
    {
        return false;
    }

    HWND progman = FindWindowW(L"Progman", nullptr);
    if (!progman || !attachParent_ || !IsWindow(attachParent_))
    {
        return false;  // Progman 没了（Explorer 重启）或父窗口失效
    }

    for (HWND hwnd : windows_)
    {
        if (!hwnd || !IsWindow(hwnd))
        {
            return false;  // 宿主窗口被系统连带销毁或尚未重建
        }
        if (GetParent(hwnd) != attachParent_)
        {
            return false;  // 被重新设置过父窗口，说明 Shell 结构变了
        }
        if (!IsWindowVisible(hwnd))
        {
            return false;  // 被隐藏了（例如 Shell 把它弄没），需要重建
        }
    }

    if (raised_)
    {
        // 新结构：父窗口必须还是 Progman，而且 DefView 还挂在上面
        if (attachParent_ != progman)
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

void DesktopLayer::EnsureZOrder()
{
    if (!raised_)
    {
        return;  // 经典结构不归这里管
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

    // 期望的 Progman 子窗口顺序（从上到下）：
    //   SHELLDLL_DefView → 我们的宿主窗口 → Shell 的 WorkerW（画系统壁纸）
    //
    // 第 1 步：检查 DefView 正下方的兄弟窗口是不是我们的宿主窗口。
    // 为什么需要反复修：换系统壁纸、幻灯片、虚拟桌面切换等会让 Shell 销毁/重建 WorkerW，
    // 重建的 WorkerW 可能插到我们上面，或者宿主窗口被挤下去。
    const HWND belowDefView = GetWindow(defView, GW_HWNDNEXT);  // z 序往下一格
    if (!IsOurHostWindow(belowDefView))
    {
        bool moved = false;
        for (HWND hwnd : windows_)
        {
            if (hwnd && IsWindow(hwnd))
            {
                // hWndInsertAfter = defView：把宿主窗口插到 DefView 后面（正下方）
                SetWindowPos(hwnd, defView, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
                moved = true;
            }
        }
        if (moved && !zOrderWarned_)
        {
            log::Warn("桌面 z 序异常，已将宿主窗口重新插入 DefView 下方");
            zOrderWarned_ = true;  // 节流：连续异常只记一次，恢复后重置
        }
    }
    else
    {
        zOrderWarned_ = false;
    }

    // 第 2 步：找 Shell 的 WorkerW。
    // 如果它不见了，说明桌面退出了 raised 状态（例如系统壁纸刚被换掉），补发一次 0x052C。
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
        if (!workerLostWarned_)
        {
            log::Warn("Shell 的 WorkerW 丢失（桌面可能退出 raised），已补发 0x052C");
            workerLostWarned_ = true;
        }
        // 再收集一次（Shell 可能同步或很快创建出来）
        for (HWND w = FindWindowExW(progman, nullptr, L"WorkerW", nullptr);
             w && workerCount < 8;
             w = FindWindowExW(progman, w, L"WorkerW", nullptr))
        {
            workers[workerCount++] = w;
        }
    }
    else
    {
        workerLostWarned_ = false;
    }

    // 第 3 步：找出 DefView 之后 z 序最底的那个子窗口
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

    // 第 4 步：只要最底下不是 WorkerW（或存在多个 WorkerW），就把它们全部压到最底。
    // 先收集再移动，避免边遍历边改 z 序造成顺序混乱。
    const bool needPush = (workerCount > 1) || (workerCount == 1 && workers[0] != last);
    if (needPush)
    {
        for (int i = 0; i < workerCount; ++i)
        {
            SetWindowPos(workers[i], HWND_BOTTOM, 0, 0, 0, 0,
                         SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
        }
    }
}

}  // namespace lwp::host
