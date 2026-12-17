#pragma once

#include <windows.h>

#include <functional>
#include <vector>

namespace lwp::host {

// 枚举所有显示器矩形（rcMonitor，物理像素，虚拟屏坐标）
bool EnumerateMonitors(std::vector<RECT>& monitors);

// 桌面结构探测结果
struct DesktopHost
{
    HWND parent = nullptr;  // 宿主窗口的父窗口
    HWND zAfter = nullptr;  // raised 结构：插到这个窗口（DefView）的正下方
    bool raised = false;    // true = Win11 24H2+ 新结构；false = 经典 WorkerW 结构
};

// 桌面挂载层：探测桌面结构、为每台显示器创建并挂载宿主窗口、维护 z 序与有效性检查。
// 只负责窗口挂载，不涉及 D3D/DComp 渲染内容。
class DesktopLayer
{
public:
    using HostDestroyedCallback = std::function<void(HWND)>;

    DesktopLayer(HINSTANCE instance, HostDestroyedCallback onDestroyed = {});
    ~DesktopLayer();

    DesktopLayer(const DesktopLayer&) = delete;
    DesktopLayer& operator=(const DesktopLayer&) = delete;

    // 注册宿主窗口类
    bool Initialize();
    void Shutdown();

    // 探测桌面结构并为每个显示器创建、挂载宿主窗口；任何一步失败都会完整回滚
    bool Setup(const std::vector<RECT>& monitors);
    // 销毁所有宿主窗口（退出或重建时调用）
    void Teardown();

    // 挂载是否仍然有效（窗口存活、父窗口与桌面结构未变）
    bool StillValid() const;
    // 修复/保持 z 序（顺序正常时不做任何操作）
    void EnsureZOrder();

    bool IsRaised() const { return raised_; }
    const std::vector<HWND>& Windows() const { return windows_; }
    const std::vector<RECT>& Monitors() const { return monitors_; }

private:
    static LRESULT CALLBACK HostProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam);
    static bool FindDesktopHost(DesktopHost& out);
    static bool IsProgmanRaised(HWND progman);

    HWND CreateHostWindow(const RECT& rect);
    bool AttachWindow(const DesktopHost& host, HWND hwnd, const RECT& rect);
    bool IsOurHostWindow(HWND hwnd) const;
    void OnHostDestroyed(HWND hwnd);

    HINSTANCE instance_ = nullptr;
    HostDestroyedCallback onDestroyed_;
    std::vector<HWND> windows_;
    std::vector<RECT> monitors_;
    HWND attachParent_ = nullptr;
    bool raised_ = false;
    bool tearingDown_ = false;
    bool classRegistered_ = false;
    bool zOrderWarned_ = false;
    bool workerLostWarned_ = false;
};

}  // namespace lwp::host
