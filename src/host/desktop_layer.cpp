#include "host/desktop_layer.h"

#include "common/log.h"

#include <utility>

namespace lwp::host {
namespace {

constexpr wchar_t kHostClassName[] = L"LWPHostWindow";

struct ClassicSearch
{
    HWND iconHost = nullptr;
    HWND defView = nullptr;
};

// EnumWindows 回调：找挂着 SHELLDLL_DefView 的顶层窗口
BOOL CALLBACK EnumFindIconHost(HWND hwnd, LPARAM lp)
{
    HWND defView = FindWindowExW(hwnd, nullptr, L"SHELLDLL_DefView", nullptr);
    if (defView)
    {
        auto* s = reinterpret_cast<ClassicSearch*>(lp);
        s->iconHost = hwnd;
        s->defView = defView;
        return FALSE;  // 找到即停
    }
    return TRUE;
}

BOOL CALLBACK EnumMonitorProc(HMONITOR monitor, HDC, LPRECT, LPARAM lp)
{
    MONITORINFO mi = {};
    mi.cbSize = sizeof(mi);
    if (GetMonitorInfoW(monitor, &mi))
    {
        auto* rects = reinterpret_cast<std::vector<RECT>*>(lp);
        rects->push_back(mi.rcMonitor);  // rcMonitor = 整台显示器（不是工作区）
    }
    return TRUE;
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
    Teardown();
    Shutdown();
}

bool DesktopLayer::Initialize()
{
    if (classRegistered_)
    {
        return true;
    }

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

LRESULT CALLBACK DesktopLayer::HostProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam)
{
    if (msg == WM_NCCREATE)
    {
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
    for (HWND& w : windows_)
    {
        if (w == hwnd)
        {
            w = nullptr;
            break;
        }
    }

    // 我们自己 Teardown 时不通知外部；Shell 重启等外部销毁才通知
    if (!tearingDown_ && onDestroyed_)
    {
        onDestroyed_(hwnd);
    }
}

bool DesktopLayer::IsProgmanRaised(HWND progman)
{
    return (GetWindowLongPtrW(progman, GWL_EXSTYLE) & WS_EX_NOREDIRECTIONBITMAP) != 0;
}

bool DesktopLayer::FindDesktopHost(DesktopHost& out)
{
    HWND progman = FindWindowW(L"Progman", nullptr);
    if (!progman)
    {
        return false;
    }

    // 特性检测（不要用 build 号判断）：Progman 有没有重定向表面
    if (IsProgmanRaised(progman))
    {
        // ---- Win11 24H2+（raised desktop）----
        // 给 Progman 发 0x052C 让 Shell 把桌面“升起”：创建子 WorkerW 画系统壁纸，
        // DefView 变成只画图标的透明层，我们的窗口插在 DefView 正下方才能露出来。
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

        HWND defView = FindWindowExW(progman, nullptr, L"SHELLDLL_DefView", nullptr);
        if (!defView)
        {
            return false;  // Shell 还没建好 DefView，等下一轮
        }

        out.parent = progman;
        out.zAfter = defView;
        out.raised = true;
        return true;
    }

    // ---- 经典结构（Win10 ~ Win11 23H2）----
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

HWND DesktopLayer::CreateHostWindow(const RECT& rect)
{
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
        //    顺序反了样式会被静默丢掉
        LONG_PTR exStyle = GetWindowLongPtrW(hwnd, GWL_EXSTYLE);
        exStyle |= WS_EX_LAYERED | WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW;
        SetWindowLongPtrW(hwnd, GWL_EXSTYLE, exStyle);
        SetLayeredWindowAttributes(hwnd, 0, 255, LWA_ALPHA);
    }

    // 3) 挂到桌面层的父窗口（新结构 = Progman，老结构 = WorkerW）
    SetParent(hwnd, host.parent);
    if (GetParent(hwnd) != host.parent)
    {
        log::Error("挂载宿主窗口失败（SetParent）：GetLastError={}", GetLastError());
        return false;
    }

    // 4) 子窗口坐标相对父窗口客户区：把显示器矩形换算成父窗口坐标
    POINT origin = { 0, 0 };
    ClientToScreen(host.parent, &origin);
    const int x = rect.left - origin.x;
    const int y = rect.top - origin.y;
    const int w = rect.right - rect.left;
    const int h = rect.bottom - rect.top;

    // 5) 定位并设置 z 序：新结构插到 DefView 正下方；老结构放顶层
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
    Teardown();  // 清掉上次残留

    if (monitors.empty())
    {
        return false;
    }

    DesktopHost host;
    if (!FindDesktopHost(host))
    {
        return false;
    }

    attachParent_ = host.parent;
    raised_ = host.raised;
    monitors_ = monitors;
    windows_.assign(monitors.size(), nullptr);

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

    EnsureZOrder();
    return true;
}

void DesktopLayer::Teardown()
{
    tearingDown_ = true;
    for (HWND hwnd : windows_)
    {
        if (hwnd && IsWindow(hwnd))
        {
            DestroyWindow(hwnd);
        }
    }
    tearingDown_ = false;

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
        return false;
    }

    for (HWND hwnd : windows_)
    {
        if (!hwnd || !IsWindow(hwnd))
        {
            return false;
        }
        if (GetParent(hwnd) != attachParent_)
        {
            return false;  // 被重新设置过父窗口，说明 Shell 结构变了
        }
        if (!IsWindowVisible(hwnd))
        {
            return false;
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
        return;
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
    const HWND belowDefView = GetWindow(defView, GW_HWNDNEXT);
    if (!IsOurHostWindow(belowDefView))
    {
        bool moved = false;
        for (HWND hwnd : windows_)
        {
            if (hwnd && IsWindow(hwnd))
            {
                SetWindowPos(hwnd, defView, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
                moved = true;
            }
        }
        if (moved && !zOrderWarned_)
        {
            log::Warn("桌面 z 序异常，已将宿主窗口重新插入 DefView 下方");
            zOrderWarned_ = true;
        }
    }
    else
    {
        zOrderWarned_ = false;
    }

    // 找 Shell 的 WorkerW；丢失说明桌面退出了 raised 状态，补发一次 0x052C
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

    // 找出 DefView 之后的最后一个子窗口（z 序最底的那个）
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

    // 只要最底下不是 WorkerW（或存在多个 WorkerW），就把它们全部压到最底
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
