#include "host/render_host.h"

#include "common/log.h"

#include <cmath>
#include <utility>

namespace lwp::host {
namespace {

constexpr float kTwoPi = 6.2831853f;

}  // namespace

RenderHost::~RenderHost()
{
    Shutdown();
}

HRESULT RenderHost::Init()
{
    Shutdown();

    D3D_FEATURE_LEVEL level = D3D_FEATURE_LEVEL_11_0;
    HRESULT hr = D3D11CreateDevice(
        nullptr,                   // 默认适配器
        D3D_DRIVER_TYPE_HARDWARE,  // 硬件 GPU
        nullptr,
        D3D11_CREATE_DEVICE_BGRA_SUPPORT,  // DComp/D2D 互通需要 BGRA 支持
        nullptr, 0,                // 默认特性等级列表
        D3D11_SDK_VERSION,
        &device_,
        &level,
        &context_);
    if (FAILED(hr))
    {
        Shutdown();
        return hr;
    }

    Microsoft::WRL::ComPtr<IDXGIDevice> dxgiDevice;
    hr = device_.As(&dxgiDevice);
    if (FAILED(hr))
    {
        Shutdown();
        return hr;
    }

    Microsoft::WRL::ComPtr<IDXGIAdapter> adapter;
    hr = dxgiDevice->GetAdapter(&adapter);
    if (FAILED(hr))
    {
        Shutdown();
        return hr;
    }

    hr = adapter->GetParent(IID_PPV_ARGS(&factory_));
    if (FAILED(hr))
    {
        Shutdown();
        return hr;
    }

    hr = DCompositionCreateDevice(dxgiDevice.Get(), IID_PPV_ARGS(&dcomp_));
    if (FAILED(hr))
    {
        Shutdown();
        return hr;
    }

    return S_OK;
}

void RenderHost::Shutdown()
{
    UnbindAll();
    dcomp_.Reset();
    factory_.Reset();
    context_.Reset();
    device_.Reset();
    deviceLost_ = false;
}

void RenderHost::ReleaseSlot(Slot& slot)
{
    slot.overlayVisual.Reset();
    slot.visual.Reset();
    slot.target.Reset();
    slot.rtv.Reset();
    slot.swapChain.Reset();
    slot.hwnd = nullptr;
    slot.width = 0;
    slot.height = 0;
}

void RenderHost::UnbindAll()
{
    for (Slot& slot : slots_)
    {
        ReleaseSlot(slot);
    }
    slots_.clear();
}

void RenderHost::UnbindWindow(HWND hwnd)
{
    for (Slot& slot : slots_)
    {
        if (slot.hwnd == hwnd)
        {
            ReleaseSlot(slot);
            return;
        }
    }
}

IDCompositionVisual* RenderHost::CreateOverlayVisual(size_t index)
{
    if (index >= slots_.size() || !dcomp_)
    {
        return nullptr;
    }

    Slot& slot = slots_[index];
    if (!slot.visual)
    {
        return nullptr;
    }
    if (slot.overlayVisual)
    {
        return slot.overlayVisual.Get();
    }

    Microsoft::WRL::ComPtr<IDCompositionVisual> overlay;
    HRESULT hr = dcomp_->CreateVisual(&overlay);
    if (FAILED(hr))
    {
        log::Error("创建叠加 visual 失败：hr=0x{:08X}", static_cast<unsigned>(hr));
        return nullptr;
    }

    // 作为内容 visual 的子节点，绘制在演示画面之上
    hr = slot.visual->AddVisual(overlay.Get(), TRUE, nullptr);
    if (FAILED(hr))
    {
        log::Error("添加叠加 visual 失败：hr=0x{:08X}", static_cast<unsigned>(hr));
        return nullptr;
    }

    hr = dcomp_->Commit();
    if (FAILED(hr))
    {
        log::Error("提交叠加 visual 失败：hr=0x{:08X}", static_cast<unsigned>(hr));
        return nullptr;
    }

    slot.overlayVisual = overlay;
    return slot.overlayVisual.Get();
}

bool RenderHost::CreateSlot(Slot& slot, HWND hwnd, UINT width, UINT height)
{
    DXGI_SWAP_CHAIN_DESC1 desc = {};
    desc.Width = width;
    desc.Height = height;
    desc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    desc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    desc.SwapEffect = DXGI_SWAP_EFFECT_FLIP_SEQUENTIAL;  // 组合交换链只支持 flip-sequential
    desc.BufferCount = 2;                                // flip 至少 2 个缓冲
    desc.SampleDesc.Count = 1;                           // flip 不支持 MSAA
    desc.AlphaMode = DXGI_ALPHA_MODE_PREMULTIPLIED;      // flip 只支持预乘 alpha
    desc.Scaling = DXGI_SCALING_STRETCH;

    Slot created;
    created.hwnd = hwnd;
    created.width = width;
    created.height = height;

    // 无窗口的“组合交换链”：不绑 HWND、不会自己显示，要交给 DComp visual 才能上屏
    HRESULT hr = factory_->CreateSwapChainForComposition(
        device_.Get(), &desc, nullptr, &created.swapChain);
    if (FAILED(hr))
    {
        log::Error("CreateSwapChainForComposition 失败：hr=0x{:08X}（{}x{}）",
                   static_cast<unsigned>(hr), width, height);
        return false;
    }

    Microsoft::WRL::ComPtr<ID3D11Texture2D> backBuffer;
    hr = created.swapChain->GetBuffer(0, IID_PPV_ARGS(&backBuffer));
    if (FAILED(hr))
    {
        log::Error("获取交换链后台缓冲失败：hr=0x{:08X}", static_cast<unsigned>(hr));
        return false;
    }

    hr = device_->CreateRenderTargetView(backBuffer.Get(), nullptr, &created.rtv);
    if (FAILED(hr))
    {
        log::Error("CreateRenderTargetView 失败：hr=0x{:08X}", static_cast<unsigned>(hr));
        return false;
    }

    // DComp 三步：target 绑窗口 → visual 内容设为交换链 → 设为根节点
    hr = dcomp_->CreateTargetForHwnd(hwnd, TRUE, &created.target);
    if (FAILED(hr))
    {
        log::Error("CreateTargetForHwnd 失败：hr=0x{:08X}", static_cast<unsigned>(hr));
        return false;
    }

    hr = dcomp_->CreateVisual(&created.visual);
    if (FAILED(hr))
    {
        log::Error("CreateVisual 失败：hr=0x{:08X}", static_cast<unsigned>(hr));
        return false;
    }

    hr = created.visual->SetContent(created.swapChain.Get());
    if (FAILED(hr))
    {
        log::Error("DComp visual SetContent 失败：hr=0x{:08X}", static_cast<unsigned>(hr));
        return false;
    }

    hr = created.target->SetRoot(created.visual.Get());
    if (FAILED(hr))
    {
        log::Error("DComp target SetRoot 失败：hr=0x{:08X}", static_cast<unsigned>(hr));
        return false;
    }

    slot = std::move(created);
    return true;
}

bool RenderHost::BindAll(const std::vector<HWND>& windows, const std::vector<RECT>& monitors)
{
    if (!device_ || !dcomp_ || windows.empty() || windows.size() != monitors.size())
    {
        return false;
    }

    UnbindAll();
    slots_.resize(windows.size());

    bool ok = true;
    for (size_t i = 0; i < windows.size(); ++i)
    {
        const UINT w = static_cast<UINT>(monitors[i].right - monitors[i].left);
        const UINT h = static_cast<UINT>(monitors[i].bottom - monitors[i].top);
        if (!windows[i] || w == 0 || h == 0 || !CreateSlot(slots_[i], windows[i], w, h))
        {
            log::Error("为显示器 {} 创建渲染资源失败", i);
            ok = false;
            break;
        }
    }

    if (!ok)
    {
        UnbindAll();
        return false;
    }

    // 所有 visual 建好后提交一次即可；之后树不变就不用再 Commit
    const HRESULT hr = dcomp_->Commit();
    if (FAILED(hr))
    {
        log::Error("DirectComposition Commit 失败：hr=0x{:08X}", static_cast<unsigned>(hr));
        UnbindAll();
        return false;
    }
    return true;
}

void RenderHost::RenderFrame()
{
    if (!context_ || slots_.empty() || deviceLost_)
    {
        return;
    }

    // 8 秒一个颜色循环（演示动画；Phase 1 替换为视频内容）
    const float t = static_cast<float>(GetTickCount64() % 8000) / 8000.0f;

    for (size_t i = 0; i < slots_.size(); ++i)
    {
        Slot& slot = slots_[i];
        if (!slot.swapChain || !slot.rtv)
        {
            continue;
        }

        // 每台显示器相位错开 60°，多屏时能一眼看出是各自独立的壁纸窗口
        const float angle = t * kTwoPi + static_cast<float>(i) * 1.0471976f;
        const float clearColor[4] = {
            0.5f + 0.5f * std::sin(angle),                // R
            0.5f + 0.5f * std::sin(angle + 2.0943951f),   // G：+120°
            0.5f + 0.5f * std::sin(angle + 4.1887902f),   // B：+240°
            1.0f,                                         // A：不透明
        };

        D3D11_VIEWPORT vp = {};
        vp.Width = static_cast<float>(slot.width);
        vp.Height = static_cast<float>(slot.height);
        vp.MaxDepth = 1.0f;
        context_->RSSetViewports(1, &vp);

        context_->OMSetRenderTargets(1, slot.rtv.GetAddressOf(), nullptr);
        context_->ClearRenderTargetView(slot.rtv.Get(), clearColor);

        // 组合交换链的 Present：把后台缓冲交给 DWM，由它合成到屏幕
        const HRESULT hr = slot.swapChain->Present(1, 0);
        if (hr == DXGI_ERROR_DEVICE_REMOVED || hr == DXGI_ERROR_DEVICE_RESET)
        {
            log::Error("Present 检测到设备丢失/重置：hr=0x{:08X}", static_cast<unsigned>(hr));
            deviceLost_ = true;
            return;
        }
    }
}

}  // namespace lwp::host
