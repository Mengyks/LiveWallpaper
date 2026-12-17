// ============================================================================
//  host/render_host —— DComp 渲染宿主（只操作 D3D11 / DXGI / DirectComposition）
//
//  它在整个程序中的位置：
//    它不创建窗口、不碰 HWND 的父子和 z 序（那是 DesktopLayer 的事），
//    而是为 DesktopLayer 给的每个宿主窗口建立：
//      1) 一条“组合交换链”（CreateSwapChainForComposition，flip 模型）
//      2) 一条绑定到该窗口的 DirectComposition visual 树，把交换链画面贴到窗口上
//
//  ---------------------------------------------------------------------------
//  核心对象关系（同一进程共享 + 每显示器一套）
//  ---------------------------------------------------------------------------
//    进程共享（Init 里创建一次）：
//      ID3D11Device / ID3D11DeviceContext  ── GPU 设备与命令上下文
//              │ QueryInterface
//              ▼
//        IDXGIDevice → IDXGIAdapter → IDXGIFactory2  ── 用来 CreateSwapChainForComposition
//              │
//              ▼
//        IDCompositionDevice  ── 用来创建 visual / 目标 / 提交 Commit
//
//    每台显示器一个 Slot（BindAll 里创建）：
//      HWND hwnd + 宽高
//      swapChain   : 组合交换链（DXGI_SWAP_EFFECT_FLIP_SEQUENTIAL，2 个缓冲）
//      rtv         : 后台缓冲的 RenderTargetView（演示动画 Clear 用）
//      target      : IDCompositionTarget（CreateTargetForHwnd 绑定到该 HWND）
//      visual      : 根 visual，内容是交换链（演示动画，兜底画面）
//      overlayVisual: visual 的子节点，空壳；WebView2 把自己的 visual 树挂到这里
//
//  visual 树的上下关系（子节点画在父节点内容之上）：
//      target
//        └─ visual（内容 = 演示动画交换链）
//             └─ overlayVisual（空）
//                  └─ WebView2 的 visual 树（由 WebPlayer put_RootVisualTarget 接入）
//    因此视频页面会盖在演示动画上面；WebView2 没加载成功时下面还有演示动画兜底。
//
//  ---------------------------------------------------------------------------
//  生命周期（由 core/app 调用）
//  ---------------------------------------------------------------------------
//    Init()                        创建 D3D11/DComp 设备（失败返回 HRESULT，由 App 重试/报错）
//    BindAll(windows, monitors)    为所有显示器建交换链 + visual（任一失败全部回滚）
//    CreateOverlayVisual(index)    给某台显示器加一个空叠加 visual（给 WebView2 用）
//    RenderFrame()                 渲染一帧演示动画（WebView2 生效后 App 会跳过调用）
//    UnbindWindow(hwnd)            某个宿主窗口被外部销毁时释放对应槽位
//    UnbindAll() / Shutdown()      重建或退出时释放全部资源
// ============================================================================

#pragma once

#include <windows.h>
#include <d3d11.h>
#include <dcomp.h>
#include <dxgi1_2.h>
#include <wrl/client.h>

#include <vector>

namespace lwp::host {

// DComp 渲染宿主：初始化 D3D11/DXGI/DirectComposition，为每台显示器维护组合交换链与 visual。
class RenderHost
{
public:
    RenderHost() = default;
    ~RenderHost();  // 析构时自动 Shutdown

    RenderHost(const RenderHost&) = delete;
    RenderHost& operator=(const RenderHost&) = delete;

    // 创建 D3D11 设备、DXGI 工厂与 DComp 设备；失败返回错误码（调用方决定重试/报错）。
    // 成功返回 S_OK。内部会先 Shutdown 清空旧状态，可重复调用（用于设备丢失后重建）。
    HRESULT Init();

    // 释放所有槽位与图形设备（退出或设备重建时调用）
    void Shutdown();

    // 按显示器为宿主窗口创建组合交换链与 DComp visual；任一失败则全部回滚并返回 false。
    // windows 与 monitors 必须同长度且一一对应（下标 i 对应第 i 台显示器）。
    bool BindAll(const std::vector<HWND>& windows, const std::vector<RECT>& monitors);

    // 释放所有显示器的渲染资源（保留 D3D11/DComp 设备本身）
    void UnbindAll();

    // 某个宿主窗口被外部销毁（如 Explorer 重启）时释放对应槽位资源；
    // 只清空 slots_[i] 的内部指针，保持 slots_ 数组长度与显示器下标对齐。
    void UnbindWindow(HWND hwnd);

    // 在指定显示器的“演示动画 visual”之上创建一个空的叠加 visual（供 WebView2 挂载）。
    // 返回的指针由 RenderHost 的 Slot 持有（借用语义）；绑定成功后需由调用方 Commit。
    // 失败返回 nullptr。
    IDCompositionVisual* CreateOverlayVisual(size_t index);

    // 演示 visual 当前是否显示（内容 = 演示交换链）
    bool DemoContentEnabled() const { return demoContentEnabled_; }

    // 显示/隐藏演示 visual 的内容（SetContent(swapChain) / SetContent(nullptr) + Commit）。
    // WebView2/mpv 等播放器内容生效后由 App 隐藏演示内容：WebView2 靠 overlay visual
    // 盖住演示画面，而 mpv 是宿主窗口里的子 HWND，需要把演示内容清空它才能露出来。
    // 隐藏只清空根 visual 的内容，不影响其子节点 overlayVisual。
    void SetDemoContentEnabled(bool enabled);

    // 渲染一帧演示动画（清屏色随时间流动）。播放器内容生效后 App 会跳过调用，
    // 失败/回退时继续调用它作为兜底画面。
    void RenderFrame();

    // 暴露 DComp 设备给 WebPlayer：WebView2 设置完 RootVisualTarget 后需要在同一个
    // DComp 设备上 Commit()，改动才会生效。
    IDCompositionDevice* DCompDevice() const { return dcomp_.Get(); }

    bool DeviceLost() const { return deviceLost_; }  // 是否检测到设备丢失/重置
    bool IsInitialized() const { return device_ != nullptr; }

private:
    // 每台显示器一套渲染资源
    struct Slot
    {
        HWND hwnd = nullptr;   // 对应的宿主窗口
        UINT width = 0;        // 显示器宽（物理像素）
        UINT height = 0;       // 显示器高（物理像素）
        Microsoft::WRL::ComPtr<IDXGISwapChain1> swapChain;   // 组合交换链（演示动画帧缓冲）
        Microsoft::WRL::ComPtr<ID3D11RenderTargetView> rtv;  // swapChain 后台缓冲的 RTV
        Microsoft::WRL::ComPtr<IDCompositionTarget> target;  // 绑定到 hwnd 的合成目标
        Microsoft::WRL::ComPtr<IDCompositionVisual> visual;  // 根 visual，内容 = swapChain
        Microsoft::WRL::ComPtr<IDCompositionVisual> overlayVisual;  // 叠加 visual（WebView2 用）
    };

    // 为一个显示器创建交换链、RTV、DComp target/visual 完整链路；失败返回 false
    bool CreateSlot(Slot& slot, HWND hwnd, UINT width, UINT height);

    // 释放单个槽位的所有 COM 对象并清空字段（幂等）
    static void ReleaseSlot(Slot& slot);

    Microsoft::WRL::ComPtr<ID3D11Device> device_;         // D3D11 设备（所有显示器共用）
    Microsoft::WRL::ComPtr<ID3D11DeviceContext> context_; // 立即执行上下文（发渲染命令）
    Microsoft::WRL::ComPtr<IDXGIFactory2> factory_;       // 创建组合交换链
    Microsoft::WRL::ComPtr<IDCompositionDevice> dcomp_;   // 创建 visual/target 与 Commit
    std::vector<Slot> slots_;                             // 每台显示器一个槽位（下标与 monitors 对齐）
    bool deviceLost_ = false;                             // Present 检测到 DEVICE_REMOVED/RESET 后置 true
    bool demoContentEnabled_ = true;                      // 演示 visual 是否显示内容（播放器生效时置 false）
};

}  // namespace lwp::host
