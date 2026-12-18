// ============================================================================
//  ui_app/core_client —— 核心壁纸服务（LiveWallpaper.exe）子进程客户端
//
//  把 UI 与真正的壁纸引擎合并为一个使用入口：
//    - MSLiveWallpaper.exe 启动时拉起 LiveWallpaper.exe --managed [--wallpaper <包目录>]
//    - 用匿名管道重定向子进程 stdin/stdout，JSON 行双向通信：
//        UI → 核心：applyWallpaper / setProperty / setPaused / setVolume / setMuted / shutdown
//        核心 → UI：status（当前壁纸/暂停原因/音量/静音）/ error
//    - 读取线程把核心 stdout 的行回调给上层（由上层 PostMessage 回 UI 线程）
//    - 作业对象 KILL_ON_JOB_CLOSE：UI 进程异常退出时系统同时结束核心，桌面恢复
//    - 核心意外退出时由上层决定重启（自动恢复壁纸）
// ============================================================================

#pragma once

#include <windows.h>

#include <atomic>
#include <filesystem>
#include <functional>
#include <mutex>
#include <string>
#include <thread>

namespace mslwp::ui {

class CoreClient
{
public:
    enum class EventKind
    {
        Line,    // 收到核心一行 JSON 事件（line 参数有效）
        Exited   // 核心 stdout 关闭/进程退出（非主动 Shutdown 时回调）
    };
    using EventSink = std::function<void(EventKind kind, const std::string& line)>;

    CoreClient() = default;
    ~CoreClient();
    CoreClient(const CoreClient&) = delete;
    CoreClient& operator=(const CoreClient&) = delete;

    void SetEventSink(EventSink sink) { eventSink_ = std::move(sink); }

    // 启动核心子进程（会先清理上一次的残留句柄/线程）
    bool Start(const std::filesystem::path& exePath, const std::wstring& wallpaperArg,
               std::string& error);
    // 是否正在运行（进程句柄有效且未标记退出）
    bool Running() const { return running_.load(); }
    // 发送一行 JSON 命令（自动追加换行）；失败返回 false
    bool Send(const std::string& jsonLine);
    // 主动关闭：先发 shutdown，等待退出，超时强杀；幂等
    void Shutdown();

private:
    void ReaderMain();
    void CloseHandles();

    HANDLE process_ = nullptr;
    HANDLE job_ = nullptr;
    HANDLE stdinWrite_ = nullptr;
    HANDLE stdoutRead_ = nullptr;
    std::thread reader_;
    std::atomic<bool> stopping_{false};
    std::atomic<bool> running_{false};
    std::mutex writeMutex_;
    EventSink eventSink_;
};

}  // namespace mslwp::ui
