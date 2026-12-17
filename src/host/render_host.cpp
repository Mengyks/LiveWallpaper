// ============================================================================
//  host/render_host 实现
//
//  阅读顺序建议：
//    Init → CreateSlot → BindAll → CreateOverlayVisual → RenderFrame
//    → ReleaseSlot / UnbindAll / Shutdown
//
//  关键 API 顺序（CreateSlot 里）：
//    CreateSwapChainForComposition → GetBuffer → CreateRenderTargetView
//    → CreateTargetForHwnd(hwnd, TRUE) → CreateVisual → SetContent(swapChain)
//    → SetRoot(visual) → Commit()
//
//  注意：
//    - 组合交换链不能绑 HWND，必须通过 DComp visual 才能上屏；
//    - flip 模型限制：BufferCount >= 2、SampleDesc.Count == 1、AlphaMode 必须是
//      PREMULTIPLIED、SwapEffect 用 FLIP_SEQUENTIAL；
//    - 修改 visual 树（SetRoot/AddVisual/SetContent 等）后必须 Commit() 才生效。
// ============================================================================

#include "host/render_host.h"

#include "common/log.h"

#include <cmath>
#include <utility>

namespace lwp::host {
namespace {

constexpr float kTwoPi = 6.2831853f;  // 2π，演示动画相位用

}  // namespace

RenderHost::~RenderHost()
{
    Shutdown();
}

// 创建整套图形设备。顺序是有依赖的：
//   D3D11 设备 → 拿到 IDXGIDevice → 拿适配器 → 拿 DXGI 工厂 → 用 DXGI 设备创建 DComp 设备。
// 任何一步失败都回滚（Shutdown）并把 HRESULT 返回给调用方（App 决定弹窗/重试）。
HRESULT RenderHost::Init()
{
    Shutdown();  // 确保从干净状态开始（支持设备丢失后重新初始化）

    D3D_FEATURE_LEVEL level = D3D_FEATURE_LEVEL_11_0;
    HRESULT hr = D3D11CreateDevice(
        nullptr,                   // 默认适配器（MVP 阶段未做双显卡选择）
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

    // 从 D3D11 设备取 DXGI 接口，后面拿工厂和创建 DComp 设备都要用
    Microsoft::WRL::ComPtr<IDXGIDevice> dxgiDevice;
    hr = device_.As(&dxgiDevice);  // As = QueryInterface 封装
    if (FAILED(hr))
    {
        Shutdown();
        return hr;
    }

    // 设备所在显卡的适配器
    Microsoft::WRL::ComPtr<IDXGIAdapter> adapter;
    hr = dxgiDevice->GetAdapter(&adapter);
    if (FAILED(hr))
    {
        Shutdown();
        return hr;
    }

    // 从适配器拿 DXGI 工厂（保证交换链建在同一张卡上）
    hr = adapter->GetParent(IID_PPV_ARGS(&factory_));
    if (FAILED(hr))
    {
        Shutdown();
        return hr;
    }

    // 用同一个 D3D11/DXGI 设备创建 DirectComposition 设备：
    // 这样 DComp 的 visual 内容（交换链）和渲染设备在同一 GPU 上，无需跨设备拷贝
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
    // 先释放所有显示器槽位（visual 引用了交换链/设备），再释放设备本身
    UnbindAll();
    dcomp_.Reset();
    factory_.Reset();
    context_.Reset();
    device_.Reset();
    deviceLost_ = false;
}

void RenderHost::ReleaseSlot(Slot& slot)
{
    // 释放顺序：子 visual（overlay）先于父 visual（它被加在父 visual 下）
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
    demoContentEnabled_ = true;  // 槽位全部释放后回到初始状态（下次 BindAll 新建的 visual 带演示内容）
}

void RenderHost::SetDemoContentEnabled(bool enabled)
{
    if (demoContentEnabled_ == enabled)
    {
        return;
    }
    demoContentEnabled_ = enabled;
    if (!dcomp_)
    {
        return;
    }

    // 只改根 visual 的内容：enabled=true 恢复为演示交换链，false 清空（子 overlay visual 不受影响）
    bool changed = false;
    for (Slot& slot : slots_)
    {
        if (!slot.visual)
        {
            continue;
        }
        const HRESULT hr = slot.visual->SetContent(enabled ? slot.swapChain.Get() : nullptr);
        if (FAILED(hr))
        {
            log::Warn("设置演示 visual 内容失败：hr=0x{:08X}", static_cast<unsigned>(hr));
            continue;
        }
        changed = true;
    }
    if (changed)
    {
        const HRESULT hr = dcomp_->Commit();
        if (FAILED(hr))
        {
            log::Error("提交演示 visual 显隐失败：hr=0x{:08X}", static_cast<unsigned>(hr));
        }
    }
}

void RenderHost::UnbindWindow(HWND hwnd)
{
    // 只释放匹配到的槽位；数组长度保持不变，等待 App 重建时 UnbindAll + BindAll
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
        return nullptr;  // 该显示器还没建好演示 visual
    }
    if (slot.overlayVisual)
    {
        return slot.overlayVisual.Get();  // 幂等：已创建直接返回
    }

    Microsoft::WRL::ComPtr<IDCompositionVisual> overlay;
    HRESULT hr = dcomp_->CreateVisual(&overlay);
    if (FAILED(hr))
    {
        log::Error("创建叠加 visual 失败：hr=0x{:08X}", static_cast<unsigned>(hr));
        return nullptr;
    }

    // 把空 overlay 加为演示 visual 的子节点（insertAbove=TRUE，参考为空 → 最上层）。
    // DComp 规则：子节点画在父节点内容之上，所以后续 WebView2 挂在 overlay 上时会盖住演示动画。
    hr = slot.visual->AddVisual(overlay.Get(), TRUE, nullptr);
    if (FAILED(hr))
    {
        log::Error("添加叠加 visual 失败：hr=0x{:08X}", static_cast<unsigned>(hr));
        return nullptr;
    }

    hr = dcomp_->Commit();  // visual 树改动需要 Commit 才生效
    if (FAILED(hr))
    {
        log::Error("提交叠加 visual 失败：hr=0x{:08X}", static_cast<unsigned>(hr));
        return nullptr;
    }

    slot.overlayVisual = overlay;  // 由 Slot 持有生命周期
    return slot.overlayVisual.Get();
}

// 为一台显示器创建完整渲染链路。任何一步失败都返回 false（局部对象 created 析构时自动释放已建资源）。
bool RenderHost::CreateSlot(Slot& slot, HWND hwnd, UINT width, UINT height)
{
    // 组合交换链描述（flip 模型，字段被 D3D/DXGI 约束得很死）
    DXGI_SWAP_CHAIN_DESC1 desc = {};
    desc.Width = width;                                   // 物理像素宽
    desc.Height = height;                                 // 物理像素高
    desc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;             // 32 位 BGRA（DComp 合成要求）
    desc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;   // 作为渲染目标输出
    desc.SwapEffect = DXGI_SWAP_EFFECT_FLIP_SEQUENTIAL;   // 组合交换链只支持 flip-sequential
    desc.BufferCount = 2;                                 // flip 至少 2 个缓冲
    desc.SampleDesc.Count = 1;                            // flip 不支持 MSAA
    desc.AlphaMode = DXGI_ALPHA_MODE_PREMULTIPLIED;       // flip 只支持预乘 alpha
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

    // 取第 0 号后台缓冲（ID3D11Texture2D），为它创建 RTV，供 ClearRenderTargetView 使用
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
    // topmost=TRUE：visual 树在窗口自身绘制内容和子 HWND 之上合成（不是 HWND 置顶，别混淆）。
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

    // 全部成功后才写回 slot；中途失败时 created 里已创建的 ComPtr 会自动 Release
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

    // 为每台显示器建资源；任何一台失败就全部回滚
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

    // 所有 visual 建好后提交一次即可；之后树不变就不用再 Commit（WebView2 绑定 overlay 时会再 Commit）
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

    // 演示动画：8 秒一个颜色循环（WebView2 没启用/加载中/失败时的兜底画面）
    const float t = static_cast<float>(GetTickCount64() % 8000) / 8000.0f;

    for (size_t i = 0; i < slots_.size(); ++i)
    {
        Slot& slot = slots_[i];
        if (!slot.swapChain || !slot.rtv)
        {
            continue;  // 槽位已被外部窗口销毁回调清空
        }

        // 每台显示器相位错开 60°，多屏时能一眼看出是各自独立的壁纸窗口
        const float angle = t * kTwoPi + static_cast<float>(i) * 1.0471976f;
        const float clearColor[4] = {
            0.5f + 0.5f * std::sin(angle),                // R
            0.5f + 0.5f * std::sin(angle + 2.0943951f),   // G：+120°
            0.5f + 0.5f * std::sin(angle + 4.1887902f),   // B：+240°
            1.0f,                                         // A：不透明（预乘 alpha）
        };

        // 设置视口（当前只清屏用不到，留给后续原生绘制）
        D3D11_VIEWPORT vp = {};
        vp.Width = static_cast<float>(slot.width);
        vp.Height = static_cast<float>(slot.height);
        vp.MaxDepth = 1.0f;
        context_->RSSetViewports(1, &vp);

        // 绑定后台缓冲为渲染目标 → 清屏成动画色
        context_->OMSetRenderTargets(1, slot.rtv.GetAddressOf(), nullptr);
        context_->ClearRenderTargetView(slot.rtv.Get(), clearColor);

        // 组合交换链 Present：把后台缓冲交给 DWM，由它按 visual 树合成到屏幕
        // 参数 1 = 等待垂直同步（约 60fps，不空转不撕裂）
        const HRESULT hr = slot.swapChain->Present(1, 0);
        if (hr == DXGI_ERROR_DEVICE_REMOVED || hr == DXGI_ERROR_DEVICE_RESET)
        {
            // 驱动更新/GPU 重置等导致设备丢失：标记出来，由看门狗调用 App::OnGraphicsLost 重建
            log::Error("Present 检测到设备丢失/重置：hr=0x{:08X}", static_cast<unsigned>(hr));
            deviceLost_ = true;
            return;
        }
    }
}

}  // namespace lwp::host
