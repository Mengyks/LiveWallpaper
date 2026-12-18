// ============================================================================
//  players/remote_player —— 播放器进程隔离代理（核心侧 Player 实现）
//
//  架构（Step 5 播放器子进程隔离）：
//    核心 LivaPaperCore.exe 只负责桌面挂载层（DesktopLayer）、渲染演示动画
//    （RenderHost）、输入/音频/系统总线、暂停聚合、属性存储与桌面挂载看门狗；
//    真正的播放器（WebView2 / mpv / IDesktopWallpaper）运行在独立的
//    PlayerHost 子进程中：
//        LivaPaperCore.exe --player-host
//    本类是核心侧的 Player 代理：实现与同进程播放器相同的 Player 接口，
//    通过 stdin/stdout JSON 行 IPC 驱动子进程，并把子进程上报的
//    内容生效状态（active）、窗口 HWND、日志、启动失败等事件同步回核心。
//
//  挂载方式：
//    核心 RebuildDesktop 仍在外层宿主窗口（DesktopLayer 挂载到 Progman/WorkerW）
//    中调用 Attach(target)。RemotePlayer 把 displayIndex / 宿主窗口 HWND /
//    显示器矩形通过 attach 命令发给子进程；子进程在宿主窗口内创建自己的渲染
//    子窗口（并通知核心窗口 HWND），WebPlayer 在子进程内用本地 DComp/WebView2
//    composition hosting 渲染到该窗口，VideoPlayer 让 mpv 嵌入该窗口。
//    宿主窗口被销毁/重建时核心照旧 DetachAll/Attach，子进程重新创建窗口/控制器。
//
//  崩溃恢复：
//    子进程 stdout 管道关闭/进程退出 → 核心检测到后立即标记 active=false
//    （OnRenderTimer 恢复演示动画兜底），销毁残留进程树（WebView2/mpv 作业对象），
//    按 500ms → 5s 退避自动重启子进程并重发完整状态（壁纸包、属性、音量、暂停、
//    帧率、系统快照、全部显示器 attach）；连续异常超过上限则停止重启并保持演示动画。
// ============================================================================

#pragma once

#include "common/json.h"
#include "players/player.h"

#include <windows.h>

#include <atomic>
#include <condition_variable>
#include <cstddef>
#include <deque>
#include <filesystem>
#include <map>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

namespace lwp::players {

class RemotePlayer final : public Player
{
public:
    RemotePlayer();
    ~RemotePlayer() override;  // 析构时 Shutdown

    RemotePlayer(const RemotePlayer&) = delete;
    RemotePlayer& operator=(const RemotePlayer&) = delete;

    // 该类型是否由 PlayerHost 子进程支持（web / video / gif / image）
    static bool IsSupportedType(std::wstring_view type);

    const wchar_t* Type() const override { return type_.c_str(); }

    // 启动 PlayerHost 子进程并下发 start 命令（异步失败通过 error 日志与事件上报）
    bool Start(const core::WallpaperPackage& package) override;
    void Attach(const DisplayTarget& target) override;
    void DetachAll() override;
    void Shutdown() override;

    void SetPaused(bool paused, std::string_view reason = {}) override;
    bool IsPaused() const override { return paused_; }

    bool HasActiveContent() const override { return active_.load(); }

    bool AcceptsPointer() const override { return acceptsPointer_; }
    bool AcceptsKeyboard() const override { return acceptsKeyboard_; }

    void OnInput(const InputEvent& event) override;
    void SetVolume(int volume, bool muted) override;
    void SetFrameLimit(int fps) override;
    void OnPropertiesChanged(const core::PropertyValues& values) override;
    void OnAudioFrame(const core::AudioFrame& frame) override;
    void OnSystemState(const core::SystemState& state) override;
    void OnWatchdog() override;

private:
    // 最近一次核心要求挂载的显示器（子进程崩溃重启后重发 attach 用）
    struct SavedAttach
    {
        std::size_t displayIndex = 0;
        HWND hostHwnd = nullptr;
        RECT monitorRect = {};
    };

    static LRESULT CALLBACK MsgWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam);
    LRESULT WndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam);

    bool EnsureMsgWindow();
    void DestroyMsgWindow();
    bool SpawnChild(std::string& error);
    void CleanupChildIo(bool killProcessTree);
    void SendStartAndState();
    void SendAttachCommand(const SavedAttach& attach);
    void QueueJson(const json::Value& doc, bool droppable = false);
    void QueueLine(std::string line, bool droppable = false);
    void DrainChildEvents();
    void OnChildEvent(const std::string& line);
    void OnChildExited();
    void ScheduleRestartAfterCrash();
    void RestartNow();
    bool ChannelOpen() const { return process_ != nullptr && !stopping_.load(); }

    void ReaderMain();
    void WriterMain();

    // ---- 壁纸/状态（UI 线程）----
    std::wstring type_;
    core::WallpaperPackage package_;
    bool hasPackage_ = false;
    bool paused_ = false;
    std::string pauseReasons_;
    int frameLimitFps_ = 30;
    bool hasVolume_ = false;
    int volume_ = 100;
    bool muted_ = false;
    bool hasProperties_ = false;
    core::PropertyValues propertyValues_;
    bool hasSystemState_ = false;
    core::SystemState lastSystemState_;
    bool acceptsPointer_ = false;
    bool acceptsKeyboard_ = false;
    bool systemAudioAllowed_ = false;

    std::map<std::size_t, SavedAttach> attachments_;

    // ---- 子进程与恢复（UI 线程）----
    HWND msgHwnd_ = nullptr;
    HANDLE process_ = nullptr;
    DWORD childPid_ = 0;
    HANDLE job_ = nullptr;
    HANDLE stdinWrite_ = nullptr;
    HANDLE stdoutRead_ = nullptr;
    std::thread reader_;
    std::thread writer_;
    std::atomic<bool> stopping_{false};
    std::atomic<bool> active_{false};
    bool childStartFailed_ = false;
    bool restartPending_ = false;
    bool restartExhausted_ = false;
    int restartAttempts_ = 0;
    ULONGLONG nextRestartTick_ = 0;
    ULONGLONG childStartTick_ = 0;

    // ---- 读取线程 → UI 线程的事件队列 ----
    std::mutex eventMutex_;
    std::deque<std::string> pendingEvents_;

    // ---- UI 线程 → 写入线程的输出队列（防止子进程卡死阻塞核心 UI 线程）----
    std::mutex outMutex_;
    std::condition_variable outCv_;
    std::deque<std::string> outQueue_;
    bool writerStop_ = false;
    bool writerBroken_ = false;
};

}  // namespace lwp::players
