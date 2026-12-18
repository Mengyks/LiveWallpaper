// ============================================================================
//  LiveWallpaper 入口（Win32 可执行程序入口 wWinMain）
//
//  程序从启动到显示出壁纸的完整路径（先看这里建立全局印象）：
//    wWinMain
//      → 设置 DPI 感知、初始化 COM、启动日志
//      → core::RunApp(instance)
//          → App::Run()                        [src/core/app.cpp]
//              → RenderHost::Init()            D3D11 设备 + DXGI + DComp
//              → DesktopLayer::Initialize()    注册宿主窗口类
//              → App::StartPlayer()            解析壁纸包（wallpaper.json）→ PlayerRegistry
//                                              按 type 创建 WebPlayer（WebView2）或 VideoPlayer（mpv）
//              → 创建隐藏控制窗口、注册热键/定时器
//              → RebuildDesktop()              探测桌面结构、创建宿主窗口、挂载画面
//              → 消息循环（渲染定时器 16ms / 看门狗 500ms / 窗口消息）
//              → 退出清理
//
//  模块划分：
//    common/log               最简文件日志（%LOCALAPPDATA%\LiveWallpaper\logs\app.log）
//    common/json              完整 JSON 解析/序列化（wallpaper.json、mpv IPC、协议 v2、settings.json）
//    common/text              UTF-16 ↔ UTF-8 转换
//    core/wallpaper_package   壁纸包加载与校验（wallpaper.json 含 properties 定义 / 旧 --wallpaper 兼容）
//    core/pause_state         暂停原因聚合（user/fullscreen/battery/locked/remote，任一原因即暂停）
//    core/property_store      壁纸属性值存储（%APPDATA%\LiveWallpaper\settings.json，外部修改检测）
//    host/desktop_layer       桌面挂载层：HWND 树操作、z 序看门狗（窗口挂到图标层下方）
//    host/render_host         DComp 渲染宿主：D3D11/DXGI/DComp、组合交换链、visual 树
//    host/input_router        鼠标输入路由（RawInput 全局捕获 → 过滤/换算 → Player::OnInput）
//    host/audio_bus           系统音频频谱（WASAPI loopback → FFT → 128 段 ≈30Hz）
//    host/system_bus          系统状态总线（时间/电源/显示/全屏/锁屏/远程 → 自动暂停 + system 事件）
//    players/player           Player 抽象接口（统一生命周期与输入/属性/音频/系统事件入口）
//    players/player_registry  按壁纸包 type 创建播放器
//    players/web/web_player   WebView2 composition hosting 播放器（type: web）
//    players/video/video_player  mpv 子进程 + IPC 播放器（type: video）
//    core/app                 主服务：控制窗口、消息分发、定时器、恢复逻辑
//
//  全局热键：
//    Ctrl+Alt+Q  退出程序（销毁宿主窗口，桌面恢复原样）
//    Ctrl+Alt+R  强制重新挂载（测试恢复逻辑，不用重启 explorer）
//    Ctrl+Alt+P  暂停/恢复壁纸（用户暂停原因；与全屏/电池/锁屏等自动原因聚合）
// ============================================================================

#include "common/log.h"
#include "core/app.h"
#include "player_host/player_host.h"

#include <windows.h>
#include <shellapi.h>

#include <string>

// Windows 桌面程序的入口。参数：
//   instance : 当前进程的实例句柄（注册窗口类/创建窗口时要用到）
//   其余三个参数本程序用不到
int WINAPI wWinMain(HINSTANCE instance, HINSTANCE, PWSTR, int)
{
    // 1) Per-Monitor V2 DPI 感知：
    //    告诉系统“我自己处理 DPI 缩放”，这样显示器矩形、窗口尺寸、GetClientRect 等
    //    拿到的都是物理像素（例如 2560×1600），而不是被系统虚拟化成逻辑像素（1280×800）。
    //    DComp/WebView2 的 put_Bounds 也按物理像素传入。
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);

    // 2) 初始化 COM（单线程单元 STA）：
    //    DirectComposition、WebView2 的异步回调都依赖 COM；必须在主线程调用。
    CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);

    // 3) 标准句柄（核心与 UI / 播放器子进程之间的 IPC 管道）不应再被更下层的子进程
    //    继承（否则 mpv/WebView2 会持有管道写端，导致父进程无法靠管道关闭检测退出）
    for (const DWORD stdId : {STD_INPUT_HANDLE, STD_OUTPUT_HANDLE, STD_ERROR_HANDLE})
    {
        const HANDLE handle = GetStdHandle(stdId);
        if (handle && handle != INVALID_HANDLE_VALUE)
        {
            SetHandleInformation(handle, HANDLE_FLAG_INHERIT, 0);
        }
    }

    // 4) 命令行参数：
    //    --managed      ：由 MSLiveWallpaper UI 启动并接管（核心壁纸服务模式）
    //    --player-host  ：播放器子进程模式（由核心启动，内部运行 WebView2/mpv 播放器）
    bool managed = false;
    bool playerHost = false;
    int argc = 0;
    if (LPWSTR* argv = CommandLineToArgvW(GetCommandLineW(), &argc))
    {
        for (int i = 1; i < argc; ++i)
        {
            if (std::wstring(argv[i]) == L"--managed")
            {
                managed = true;
            }
            else if (std::wstring(argv[i]) == L"--player-host")
            {
                playerHost = true;
            }
        }
        LocalFree(argv);
    }

    // 5) 日志：核心写 %LOCALAPPDATA%\LiveWallpaper\logs\app.log；
    //    播放器子进程写 player.log（并通过日志旁路转发给核心，统一写入 app.log）
    int exitCode = 0;
    if (playerHost)
    {
        lwp::log::InitForAppFile(L"LiveWallpaper", L"player.log");
        exitCode = lwp::player_host::RunPlayerHost(instance);
    }
    else
    {
        lwp::log::Init();
        exitCode = lwp::core::RunApp(instance, managed);
    }

    // 6) 收尾：关闭日志、反初始化 COM
    lwp::log::Shutdown();
    CoUninitialize();
    return exitCode;
}
