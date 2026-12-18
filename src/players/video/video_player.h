// ============================================================================
//  players/video/video_player —— mpv 子进程视频播放器（Player 接口的 "video" 实现；
//  "gif" 类型动图也复用本播放器循环播放）
//
//  为什么用 mpv 子进程而不是把 libmpv 链进本进程：
//    - 进程隔离：mpv 崩溃/卡死不会拖垮主服务，退出时杀掉子进程即可恢复桌面；
//    - 许可与体积：mpv 可执行文件由脚本单独下载（third_party/mpv，不入库），
//      主程序不需要链接 libmpv；
//    - 渲染方式：mpv 通过 --wid=<宿主窗口 HWND> 在我们的宿主窗口里创建子窗口并用
//      vo=gpu（D3D11）硬解渲染；宿主窗口本身仍是 DesktopLayer 挂载的 DComp 窗口，
//      App 在视频生效时隐藏底层演示 visual（HasActiveContent()），让 mpv 子窗口露出来。
//
//  ---------------------------------------------------------------------------
//  一次挂载的流程（每台显示器一个 mpv 进程）
//  ---------------------------------------------------------------------------
//    Start(包)：解析 mpv.exe 位置、校验视频路径、保存 arguments（loop/muted/hwdec）
//    Attach(显示器)：
//      1) 生成唯一 IPC 管道名 \\.\pipe\LiveWallpaper-mpv-<pid>-<显示器>-<序号>
//      2) CreateProcess 启动 mpv：
//           --no-config --vo=gpu --gpu-context=d3d11 --hwdec=auto-safe
//           --loop-file=inf --mute=yes --panscan=1.0 --wid=0x<HWND>
//           --input-ipc-server=<管道名>
//      3) 管道读取线程等待 mpv 创建管道 → 连接 → 发送 observe_property
//         （vo-configured / pause / core-idle）与当前暂停状态
//      4) 读到 vo-configured=true → active=true → App 隐藏演示动画，露出 mpv 画面
//    SetPaused：向所有已连接的 mpv 发送 set_property pause true/false；
//               paused_ 保留，重挂/重建后的新进程启动时自动带 --pause 并同步状态
//    DetachAll / CloseEntry：发送 quit → 等待退出 → 超时强杀 → 回收读取线程
//    mpv 意外退出/播放错误：管道断开 → active=false → App 恢复演示动画兜底
//
//  防孤儿进程：所有 mpv 进程加入一个 "KILL_ON_JOB_CLOSE" 作业对象，
//  本进程无论正常退出还是崩溃，系统都会结束全部 mpv 子进程。
// ============================================================================

#pragma once

#include "players/player.h"

#include <atomic>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

namespace lwp::players {

class VideoPlayer final : public Player
{
public:
    VideoPlayer();
    ~VideoPlayer() override;  // 析构时 Shutdown

    VideoPlayer(const VideoPlayer&) = delete;
    VideoPlayer& operator=(const VideoPlayer&) = delete;

    const wchar_t* Type() const override { return L"video"; }

    // 准备播放器：查找 mpv.exe、保存视频路径与播放参数。
    // 找不到 mpv 或参数无效时返回 false（App 回退演示动画）。
    bool Start(const core::WallpaperPackage& package) override;

    // 为该显示器启动一个 mpv 进程并异步连接 IPC（失败只记日志，演示动画兜底）
    void Attach(const DisplayTarget& target) override;

    // 结束所有 mpv 进程（宿主窗口重建/销毁前调用；重挂时会重新 Spawn）
    void DetachAll() override;

    // 释放全部资源（退出时；幂等）
    void Shutdown() override;

    // 暂停/恢复：向所有 mpv 实例发送 set_property pause；状态保留给重建后的新进程
    void SetPaused(bool paused, std::string_view reason = {}) override;
    bool IsPaused() const override { return paused_; }

    // 运行时音量/静音：向所有 mpv 实例发送 set_property volume/mute；
    // 未收到过 SetVolume 时保持壁纸包 arguments.muted 的默认行为
    void SetVolume(int volume, bool muted) override;

    // 任一显示器的 mpv 已配置好视频输出（vo-configured=true）即视为有内容生效
    bool HasActiveContent() const override;

private:
    // 管道读取线程与 UI 线程共享的状态（shared_ptr 保证线程退出前对象存活）
    struct SharedState
    {
        std::atomic<bool> active{false};  // mpv 视频输出是否就绪
        std::atomic<bool> stop{false};    // 通知线程退出
        std::atomic<bool> paused{false};  // 最新暂停状态（连接建立时同步给 mpv）
        std::atomic<bool> volumeControlled{false};  // 是否由宿主控制音量/静音
        std::atomic<int> volume{100};               // 运行时音量 0..100
        std::atomic<bool> muted{true};              // 运行时静音
        HANDLE stopEvent = nullptr;       // 手动重置事件：唤醒等待中的线程
        HANDLE readEvent = nullptr;       // 异步读的完成事件（手动重置）
        HANDLE writeEvent = nullptr;      // 异步写的完成事件（手动重置）
        std::mutex pipeMutex;             // 保护 pipe（UI 写命令 vs 线程读/清理）
        // 已连接的 IPC 管道客户端句柄（以 FILE_FLAG_OVERLAPPED 打开：
        // 同步句柄上阻塞的 ReadFile 会把其他线程的 WriteFile 串行化卡住，必须用异步 I/O）
        HANDLE pipe = INVALID_HANDLE_VALUE;
        ~SharedState();
    };

    // 每台显示器一条记录
    struct Entry
    {
        std::size_t displayIndex = 0;  // 显示器下标
        HWND hwnd = nullptr;           // 宿主窗口（mpv --wid）
        RECT rect = {};                // 显示器矩形（物理像素）
        HANDLE process = nullptr;      // mpv 进程句柄
        std::wstring pipeName;         // 本次实例唯一的 IPC 管道名
        std::shared_ptr<SharedState> state;
        std::thread reader;            // IPC 连接/读取线程
    };

    // 启动一个 mpv 进程并启动 IPC 线程；失败返回 nullptr
    std::unique_ptr<Entry> SpawnEntry(const DisplayTarget& target);
    // 结束进程、断开管道并回收线程（幂等）
    void CloseEntry(Entry& entry);
    // 生成 mpv 命令行（参数已按 Windows 规则加引号）
    std::wstring BuildCommandLine(const Entry& entry, HWND hwnd) const;
    // 管道线程入口：等待管道 → 连接 → 发初始命令 → 逐行读取事件
    void PipeThreadMain(std::shared_ptr<SharedState> state, std::wstring pipeName,
                        std::size_t displayIndex);
    // 处理一行 mpv IPC 输出（property-change / file-loaded / end-file 等）
    void HandleIpcLine(SharedState& state, std::size_t displayIndex, std::string_view line);
    // 线程安全地向管道写一行 JSON（未连接返回 false）
    static bool WritePipeLine(SharedState& state, std::string_view line);

    std::filesystem::path mpvExe_;     // mpv.exe 绝对路径
    std::filesystem::path entryPath_;  // 视频文件绝对路径
    core::VideoArguments videoArgs_;   // 播放参数（来自壁纸包 arguments）
    bool started_ = false;             // Start 是否成功
    HANDLE job_ = nullptr;             // 作业对象：本进程退出时结束全部 mpv 子进程
    std::vector<std::unique_ptr<Entry>> entries_;  // 每台显示器一个 mpv
    std::uint64_t spawnCounter_ = 0;   // 管道名/日志用递增序号
    bool paused_ = false;              // 当前暂停状态（跨重挂保留）
    bool volumeControlled_ = false;    // 是否由宿主控制音量/静音
    int volume_ = 100;                 // 运行时音量 0..100
    bool muted_ = false;               // 运行时静音
};

}  // namespace lwp::players
