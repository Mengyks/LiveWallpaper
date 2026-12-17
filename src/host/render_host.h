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
    ~RenderHost();

    RenderHost(const RenderHost&) = delete;
    RenderHost& operator=(const RenderHost&) = delete;

    // 创建 D3D11 设备、DXGI 工厂与 DComp 设备；失败返回错误码（调用方决定重试/报错）
    HRESULT Init();
    void Shutdown();

    // 按显示器为宿主窗口创建组合交换链与 DComp visual；任一失败则全部回滚
    bool BindAll(const std::vector<HWND>& windows, const std::vector<RECT>& monitors);
    void UnbindAll();
    // 某个宿主窗口被销毁时释放对应槽位资源
    void UnbindWindow(HWND hwnd);

    // 渲染一帧（当前为演示动画：清屏色随时间流动；WebView2 内容加载后由 App 跳过调用）
    void RenderFrame();

    // 在指定显示器的内容 visual 之上创建一个空的叠加 visual（供 WebView2 visual hosting 使用）
    IDCompositionVisual* CreateOverlayVisual(size_t index);
    IDCompositionDevice* DCompDevice() const { return dcomp_.Get(); }

    bool DeviceLost() const { return deviceLost_; }
    bool IsInitialized() const { return device_ != nullptr; }

private:
    struct Slot
    {
        HWND hwnd = nullptr;
        UINT width = 0;
        UINT height = 0;
        Microsoft::WRL::ComPtr<IDXGISwapChain1> swapChain;
        Microsoft::WRL::ComPtr<ID3D11RenderTargetView> rtv;
        Microsoft::WRL::ComPtr<IDCompositionTarget> target;
        Microsoft::WRL::ComPtr<IDCompositionVisual> visual;
        Microsoft::WRL::ComPtr<IDCompositionVisual> overlayVisual;
    };

    bool CreateSlot(Slot& slot, HWND hwnd, UINT width, UINT height);
    static void ReleaseSlot(Slot& slot);

    Microsoft::WRL::ComPtr<ID3D11Device> device_;
    Microsoft::WRL::ComPtr<ID3D11DeviceContext> context_;
    Microsoft::WRL::ComPtr<IDXGIFactory2> factory_;
    Microsoft::WRL::ComPtr<IDCompositionDevice> dcomp_;
    std::vector<Slot> slots_;
    bool deviceLost_ = false;
};

}  // namespace lwp::host
