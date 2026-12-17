// ============================================================================
//  LiveWallpaper 入口（阶段 A：模块化收口）
//
//  模块划分：
//    common/log         最简文件日志（%LOCALAPPDATA%\LiveWallpaper\logs\app.log）
//    host/desktop_layer 桌面挂载层：桌面结构探测、宿主窗口挂载、z 序看门狗
//    host/render_host   DComp 渲染宿主：D3D11 设备、组合交换链、visual
//    core/app           主服务：控制窗口、热键、定时器、恢复逻辑
//
//  当前画面仍是清屏色演示动画（Phase 1 替换为视频壁纸）。
//  全局热键：Ctrl+Alt+Q 退出、Ctrl+Alt+R 强制重新挂载。
// ============================================================================

#include "common/log.h"
#include "core/app.h"

#include <windows.h>

int WINAPI wWinMain(HINSTANCE instance, HINSTANCE, PWSTR, int)
{
    // Per-Monitor V2 DPI 感知：显示器矩形、窗口尺寸都按物理像素（DComp 也按物理像素合成）
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);

    // 初始化 COM（DComp/DXGI 需要）
    CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);

    lwp::log::Init();
    const int exitCode = lwp::core::RunApp(instance);
    lwp::log::Shutdown();

    CoUninitialize();
    return exitCode;
}
