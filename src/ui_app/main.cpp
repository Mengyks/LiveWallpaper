// ============================================================================
//  ui_app/main —— MSLiveWallpaper UI 原型入口
//
//  用法：
//    MSLiveWallpaper.exe                 启动界面（托盘常驻）
//    MSLiveWallpaper.exe --library <dir> 额外加入一个壁纸库目录（可重复，测试用）
//
//  单实例：已有实例运行时，通知已有窗口显示主界面后退出。
// ============================================================================

#include "ui_app/ui_app.h"

#include "common/log.h"
#include "common/text.h"

#include <windows.h>
#include <shellapi.h>

#include <filesystem>
#include <string>
#include <vector>

namespace {

// 命令行参数：--library 指定附加壁纸库；--autostart 由开机自启动拉起（隐藏到托盘）
struct CommandLineOptions
{
    std::vector<std::filesystem::path> extraLibraries;
    bool autostart = false;
};

// 从命令行解析 --library <dir> / --library=<dir> 与 --autostart；
// 相对路径按当前工作目录转绝对路径
CommandLineOptions ParseCommandLine(const wchar_t* commandLine)
{
    CommandLineOptions result;
    int argc = 0;
    LPWSTR* argv = CommandLineToArgvW(commandLine, &argc);
    if (!argv)
    {
        return result;
    }
    for (int i = 1; i < argc; ++i)
    {
        const std::wstring arg = argv[i];
        if (arg == L"--autostart" || arg == L"--minimized")
        {
            result.autostart = true;
            continue;
        }
        std::wstring value;
        if (arg == L"--library" && i + 1 < argc)
        {
            value = argv[++i];
        }
        else if (arg.rfind(L"--library=", 0) == 0)
        {
            value = arg.substr(10);
        }
        if (value.empty())
        {
            continue;
        }
        std::filesystem::path path(value);
        std::error_code ec;
        if (path.is_relative())
        {
            path = std::filesystem::absolute(path, ec);
        }
        if (!path.empty())
        {
            result.extraLibraries.push_back(path);
        }
    }
    LocalFree(argv);
    return result;
}

}  // namespace

int WINAPI wWinMain(HINSTANCE instance, HINSTANCE, PWSTR, int showCmd)
{
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    const HRESULT comHr = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);

    lwp::log::InitForApp(L"MSLiveWallpaper");
    lwp::log::Info("===== MSLiveWallpaper UI 进程启动 =====");

    // 单实例：把已运行实例的主界面唤到前台后退出（无 UI 自动化/多开需求）
    HANDLE singleInstance = CreateMutexW(nullptr, TRUE, L"Local\\MSLiveWallpaper.UI.SingleInstance");
    const bool alreadyRunning = singleInstance != nullptr && GetLastError() == ERROR_ALREADY_EXISTS;
    if (alreadyRunning)
    {
        const CommandLineOptions earlyOptions = ParseCommandLine(GetCommandLineW());
        if (HWND existing = FindWindowW(mslwp::ui::kUiWindowClass, nullptr))
        {
            if (!earlyOptions.autostart)
            {
                PostMessageW(existing, mslwp::ui::kUiMsgShowWindow, 0, 0);
                lwp::log::Info("已有实例在运行，已通知其显示主界面，本进程退出");
            }
            else
            {
                lwp::log::Info("已有实例在运行（开机自启动触发），本进程静默退出");
            }
        }
        else
        {
            lwp::log::Warn("检测到单实例互斥量但未找到主窗口，继续启动");
        }
        lwp::log::Shutdown();
        if (singleInstance)
        {
            CloseHandle(singleInstance);
        }
        if (SUCCEEDED(comHr))
        {
            CoUninitialize();
        }
        return 0;
    }

    const CommandLineOptions options = ParseCommandLine(GetCommandLineW());
    for (const auto& dir : options.extraLibraries)
    {
        lwp::log::Info("附加壁纸库：{}", lwp::text::WideToUtf8(dir.wstring()));
    }
    if (options.autostart)
    {
        lwp::log::Info("开机自启动模式：主窗口隐藏到托盘，自动启动核心壁纸服务");
    }

    int exitCode = 0;
    {
        mslwp::ui::UiApp app;
        exitCode = app.Run(instance, showCmd, options.extraLibraries, options.autostart);
    }

    lwp::log::Info("===== MSLiveWallpaper UI 进程结束（退出码 {}）=====", exitCode);
    lwp::log::Shutdown();
    if (singleInstance)
    {
        ReleaseMutex(singleInstance);
        CloseHandle(singleInstance);
    }
    if (SUCCEEDED(comHr))
    {
        CoUninitialize();
    }
    return exitCode;
}
