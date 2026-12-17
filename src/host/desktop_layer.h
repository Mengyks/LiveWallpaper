// ============================================================================
//  host/desktop_layer —— 桌面挂载层（只操作 HWND 树，不管 D3D/DComp 画面）
//
//  它解决的核心问题：
//    把“每个显示器一个宿主窗口”塞进 Windows 桌面的窗口 z 序里正确的位置，
//    让壁纸显示在桌面图标下面、系统壁纸上面，并且在 Shell 变化时自动修复。
//
//  ---------------------------------------------------------------------------
//  背景：两套 z 序不要混淆
//  ---------------------------------------------------------------------------
//    1) HWND z 序（本文件负责）：
//       同一父窗口下的子窗口按 z 序从上到下排列；
//       GetWindow(hwnd, GW_HWNDNEXT) 取“下面一个”兄弟窗口；
//       SetWindowPos(hwnd, hWndInsertAfter, ...) 把 hwnd 插到 hWndInsertAfter 的
//       **后面**（也就是 z 序的下方/被它盖住的那一侧）。
//
//    2) DComp visual z 序（render_host 负责）：
//       同一个 HWND 内部，DirectComposition visual 树的父子/兄弟顺序。
//       DComp 画面永远跳不出自己的宿主窗口，所以它无法越过 DefView 图标层。
//
//  ---------------------------------------------------------------------------
//  Windows 11 24H2+ "raised desktop" 的窗口结构（本机 26H2 实测）：
//  ---------------------------------------------------------------------------
//      Progman（顶层窗口，带 WS_EX_NOREDIRECTIONBITMAP，没有 GDI 重定向表面）
//        ├─ SHELLDLL_DefView   桌面图标/文字层（最上面）
//        ├─ LWPHostWindow      我们的壁纸宿主窗口（WS_CHILD，夹在中间）
//        └─ WorkerW            Shell 画系统壁纸的窗口（最下面）
//
//    关键顺序要求（progman 子窗口从上到下）：
//      SHELLDLL_DefView  →  我们的宿主窗口  →  WorkerW
//
//    还必须在挂载前给 Progman 发未公开消息 0x052C，让 Shell 把桌面“升起”
//    （创建子 WorkerW 画系统壁纸、让 DefView 变成只画图标的透明层）。
//
//  ---------------------------------------------------------------------------
//  经典结构（Win10 ~ Win11 23H2，本机未实测，仅保留兼容分支）：
//  ---------------------------------------------------------------------------
//    Progman 发 0x052C 后产生顶层 WorkerW；找到“挂着 SHELLDLL_DefView 的顶层窗口”
//    之后的第一个顶层 WorkerW，把宿主窗口 SetParent 到它下面。
//
//  ---------------------------------------------------------------------------
//  生命周期（由 core/app 调用）：
//  ---------------------------------------------------------------------------
//    Initialize()                注册宿主窗口类（整个进程一次）
//    Setup(monitors)             探测桌面结构 + 给每个显示器创建并挂载窗口；
//                                任何一步失败都 Teardown 完整回滚
//    StillValid()                看门狗每 500ms 检查挂载是否还有效
//    EnsureZOrder()              看门狗/挂载后调用：顺序不对才重新插入，正常时无操作
//    Teardown()                  销毁所有宿主窗口（退出或重建时）
//    Shutdown()                  注销窗口类（退出时）
//
//    宿主窗口如果被“外部”销毁（最典型的是 Explorer 重启导致 Progman 整棵子树销毁），
//    HostProc 会收到 WM_DESTROY，并把回调 onDestroyed_(hwnd) 抛给上层（App），
//    让上层先释放绑定在这个窗口上的渲染资源；随后看门狗检测到失效并重建。
//    注意：自己调用 Teardown() 时 tearingDown_=true，不会触发这个回调。
// ============================================================================

#pragma once

#include <windows.h>

#include <functional>
#include <vector>

namespace lwp::host {

// 枚举所有显示器矩形（rcMonitor：整台显示器，不是工作区；物理像素、虚拟屏坐标）
// 例如双屏时第二块屏的 left 可能是负数。
bool EnumerateMonitors(std::vector<RECT>& monitors);

// 桌面结构探测结果
struct DesktopHost
{
    HWND parent = nullptr;  // 宿主窗口要 SetParent 到的父窗口（raised = Progman；经典 = WorkerW）
    HWND zAfter = nullptr;  // 仅 raised 用：窗口插入到这个窗口的正下方（SHELLDLL_DefView）
    bool raised = false;    // true = Win11 24H2+ 新结构；false = 经典 WorkerW 结构
};

// 桌面挂载层：探测桌面结构、为每台显示器创建并挂载宿主窗口、维护 z 序与有效性检查。
// 只负责窗口挂载，不涉及 D3D/DComp 渲染内容。
class DesktopLayer
{
public:
    // 宿主窗口被外部销毁（不是 Teardown 主动销毁）时的回调。
    // App 收到后会释放绑定在该 HWND 上的 WebView2/DComp 资源。
    using HostDestroyedCallback = std::function<void(HWND)>;

    DesktopLayer(HINSTANCE instance, HostDestroyedCallback onDestroyed = {});
    ~DesktopLayer();

    DesktopLayer(const DesktopLayer&) = delete;
    DesktopLayer& operator=(const DesktopLayer&) = delete;

    // 注册宿主窗口类（kHostClassName）。重复调用安全（已注册直接返回 true）
    bool Initialize();
    // 注销宿主窗口类（进程退出前调用；应在所有宿主窗口销毁之后）
    void Shutdown();

    // 探测桌面结构并为每个显示器创建、挂载宿主窗口；任何一步失败都会完整回滚。
    // 返回 false 常见原因：Shell 还没准备好（Progman / DefView 没建好，例如 Explorer 刚重启）。
    bool Setup(const std::vector<RECT>& monitors);
    // 销毁所有宿主窗口（退出或重建时调用）。幂等。
    void Teardown();

    // 看门狗用：挂载是否仍然有效？
    // 检查：窗口存活、父窗口仍是当初挂的那个、窗口可见、raised 下父窗口仍是 Progman 且 DefView 还在。
    // 注意：这里不检查 Shell 的 WorkerW（它可能被换壁纸等操作重建），那由 EnsureZOrder 处理。
    bool StillValid() const;

    // 修复/保持 raised 结构下的 z 序（挂载后调用一次；看门狗每 500ms 也会调用）：
    //   期望顺序（从上到下）：SHELLDLL_DefView → 我们的宿主窗口 → Shell 的 WorkerW
    //   - DefView 正下方不是我们的窗口 → 把所有宿主窗口重新 SetWindowPos 插到 DefView 后面
    //   - WorkerW 消失（Shell 退出 raised）→ 补发 0x052C 让 Shell 重建
    //   - 有多个 WorkerW 或最底不是 WorkerW → 把它们都压到 HWND_BOTTOM
    // 顺序正常时不做任何窗口移动，不会闪烁；日志有节流，避免每 500ms 刷屏。
    void EnsureZOrder();

    bool IsRaised() const { return raised_; }                      // 当前是否 raised 结构
    const std::vector<HWND>& Windows() const { return windows_; }  // 与 monitors 下标一一对应；外部销毁后为 nullptr
    const std::vector<RECT>& Monitors() const { return monitors_; }  // 最近一次 Setup 的显示器矩形列表

private:
    // 宿主窗口过程：WM_DESTROY 时清空对应槽位，并在“外部销毁”时回调上层
    static LRESULT CALLBACK HostProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam);

    // 探测当前 Shell 的桌面结构（raised 还是经典），决定 parent / zAfter
    static bool FindDesktopHost(DesktopHost& out);

    // 特性检测：Progman 是否带 WS_EX_NOREDIRECTIONBITMAP（raised 结构的标志）
    static bool IsProgmanRaised(HWND progman);

    // 创建顶层弹窗形式的宿主窗口（AttachWindow 会把它改成 WS_CHILD 并挂到桌面）
    HWND CreateHostWindow(const RECT& rect);

    // 把已创建的宿主窗口挂到桌面层：改样式 → 设 layered（必须在 SetParent 之前）→ SetParent → 定位
    bool AttachWindow(const DesktopHost& host, HWND hwnd, const RECT& rect);

    // 这个 HWND 是否是我们当前管理中的某个宿主窗口
    bool IsOurHostWindow(HWND hwnd) const;

    // HostProc 收到 WM_DESTROY 时调用：把槽位置空；外部销毁时通知 onDestroyed_
    void OnHostDestroyed(HWND hwnd);

    HINSTANCE instance_ = nullptr;             // 注册窗口类用
    HostDestroyedCallback onDestroyed_;        // 外部销毁回调（由 App 构造时传入）
    std::vector<HWND> windows_;                // 每台显示器一个宿主窗口，与 monitors_ 同下标
    std::vector<RECT> monitors_;               // 每台显示器的矩形（物理像素）
    HWND attachParent_ = nullptr;              // 当前挂载到的父窗口（raised = Progman；经典 = WorkerW）
    bool raised_ = false;                      // 当前是否为 raised 结构
    bool tearingDown_ = false;                 // true 表示正在主动 Teardown，用于抑制销毁回调
    bool classRegistered_ = false;             // 宿主窗口类是否已注册
    bool zOrderWarned_ = false;                // z 序异常日志节流标记（异常持续时只记一次）
    bool workerLostWarned_ = false;            // WorkerW 丢失日志节流标记
};

}  // namespace lwp::host
