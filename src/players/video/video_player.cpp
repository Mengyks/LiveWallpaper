// ============================================================================
//  players/video/video_player 实现
//
//  阅读顺序建议：
//    Start → Attach → SpawnEntry / BuildCommandLine → PipeThreadMain
//    → HandleIpcLine → SetPaused → CloseEntry / DetachAll / Shutdown
//
//  关键点：
//    - 一台显示器一个 mpv 进程（mpv 一个进程只能绑定一个窗口）。
//    - IPC：mpv 的 --input-ipc-server 在 Windows 上是命名管道（我们做客户端）。
//      mpv 启动后异步创建管道，所以连接线程用重试循环；未连上时写命令静默忽略，
//      连上后先 observe_property 并把当前暂停状态同步过去。
//    - 渲染：--wid=<宿主窗口 HWND> 让 mpv 在宿主窗口内创建子窗口并用 vo=gpu
//      （gpu-context=d3d11）硬解输出；宿主窗口的 DComp 演示 visual 由 App 在
//      active 时隐藏（SetDemoContentEnabled(false)），mpv 子窗口就能露出来。
//    - 兜底：mpv 找不到/启动失败/播放错误/进程退出 → active=false，App 恢复演示动画。
// ============================================================================

#include "players/video/video_player.h"

#include "common/json.h"
#include "common/log.h"
#include "common/text.h"

#include <windows.h>

#include <algorithm>
#include <format>
#include <system_error>
#include <utility>

namespace lwp::players {
namespace {

// Windows 命令行参数加引号（遵循 CommandLineToArgvW 的转义规则）：
// 含空白/引号的参数整体包引号，参数内的反斜杠和引号按规则成对转义。
std::wstring QuoteArg(const std::wstring& arg)
{
    if (!arg.empty() && arg.find_first_of(L" \t\n\v\"") == std::wstring::npos)
    {
        return arg;
    }
    std::wstring out = L"\"";
    for (std::size_t i = 0; i < arg.size(); ++i)
    {
        std::size_t backslashes = 0;
        while (i < arg.size() && arg[i] == L'\\')
        {
            ++i;
            ++backslashes;
        }
        if (i == arg.size())
        {
            // 末尾反斜杠后面紧跟结束引号 → 反斜杠数量翻倍
            out.append(backslashes * 2, L'\\');
            break;
        }
        if (arg[i] == L'"')
        {
            out.append(backslashes * 2 + 1, L'\\');
            out.push_back(L'"');
        }
        else
        {
            out.append(backslashes, L'\\');
            out.push_back(arg[i]);
        }
    }
    out.push_back(L'"');
    return out;
}

// 获取本程序所在目录（用于查找随程序分发的 mpv）
std::filesystem::path ModuleDirectory()
{
    wchar_t modulePath[MAX_PATH];
    const DWORD n = GetModuleFileNameW(nullptr, modulePath, MAX_PATH);
    if (n == 0 || n >= MAX_PATH)
    {
        return {};
    }
    return std::filesystem::path(modulePath).parent_path();
}

// 查找 mpv.exe 的位置（按优先级）：
//   1) 环境变量 LWP_MPV（可指向 mpv.exe 或包含 mpv.exe 的目录）
//   2) <exe目录>\mpv\mpv.exe
//   3) <exe目录>\mpv.exe
//   4) <exe目录>\..\..\third_party\mpv\mpv.exe（开发目录：build\bin 回推仓库根）
std::filesystem::path FindMpvExecutable()
{
    std::error_code ec;
    auto usable = [&ec](const std::filesystem::path& path) -> bool {
        ec.clear();
        return !path.empty() && std::filesystem::is_regular_file(path, ec);
    };

    wchar_t envBuf[32768];
    const DWORD envLen = GetEnvironmentVariableW(L"LWP_MPV", envBuf, 32768);
    if (envLen > 0 && envLen < 32768)
    {
        std::filesystem::path candidate(envBuf);
        ec.clear();
        if (std::filesystem::is_directory(candidate, ec))
        {
            candidate /= L"mpv.exe";
        }
        if (usable(candidate))
        {
            return candidate;
        }
        log::Warn("环境变量 LWP_MPV 指向的 mpv 不存在：{}", text::WideToUtf8(candidate.wstring()));
    }

    const std::filesystem::path exeDir = ModuleDirectory();
    if (exeDir.empty())
    {
        return {};
    }

    const std::filesystem::path candidates[] = {
        exeDir / L"mpv" / L"mpv.exe",
        exeDir / L"mpv.exe",
        exeDir / L".." / L".." / L"third_party" / L"mpv" / L"mpv.exe",
    };
    for (const auto& candidate : candidates)
    {
        if (usable(candidate))
        {
            const std::filesystem::path canonical = std::filesystem::weakly_canonical(candidate, ec);
            return ec ? candidate : canonical;
        }
        ec.clear();
    }
    return {};
}

}  // namespace

VideoPlayer::SharedState::~SharedState()
{
    if (stopEvent)
    {
        CloseHandle(stopEvent);
        stopEvent = nullptr;
    }
    if (readEvent)
    {
        CloseHandle(readEvent);
        readEvent = nullptr;
    }
    if (writeEvent)
    {
        CloseHandle(writeEvent);
        writeEvent = nullptr;
    }
    if (pipe != INVALID_HANDLE_VALUE)
    {
        // 正常情况下线程退出时已关闭管道；这里只是兜底
        CloseHandle(pipe);
        pipe = INVALID_HANDLE_VALUE;
    }
}

VideoPlayer::VideoPlayer() = default;

VideoPlayer::~VideoPlayer()
{
    Shutdown();
}

bool VideoPlayer::Start(const core::WallpaperPackage& package)
{
    if (started_)
    {
        return true;
    }
    // video 与 gif 共用 mpv 后端（GIF 由 ffmpeg 解码、--loop-file=inf 循环播放）
    if (package.type != L"video" && package.type != L"gif")
    {
        log::Error("VideoPlayer 只能播放 video/gif 类型壁纸包（收到 type={}）",
                   text::WideToUtf8(package.type));
        return false;
    }

    mpvExe_ = FindMpvExecutable();
    if (mpvExe_.empty())
    {
        log::Warn("未找到 mpv.exe（查找顺序：LWP_MPV → <exe目录>\\mpv\\mpv.exe → <exe目录>\\mpv.exe → third_party\\mpv\\mpv.exe），视频壁纸不可用");
        return false;
    }
    entryPath_ = package.EntryPath();
    videoArgs_ = package.video;

    // 作业对象：本进程退出/崩溃时（最后一个句柄关闭）系统自动结束全部 mpv 子进程
    if (!job_)
    {
        job_ = CreateJobObjectW(nullptr, nullptr);
        if (job_)
        {
            JOBOBJECT_EXTENDED_LIMIT_INFORMATION info = {};
            info.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
            if (!SetInformationJobObject(job_, JobObjectExtendedLimitInformation, &info,
                                         sizeof(info)))
            {
                log::Warn("设置 mpv 作业对象失败：GetLastError={}", GetLastError());
            }
        }
        else
        {
            log::Warn("创建 mpv 作业对象失败：GetLastError={}", GetLastError());
        }
    }

    started_ = true;
    log::Info("VideoPlayer 启动：mpv={}，视频={}，loop={} muted={} hwdec={}",
              text::WideToUtf8(mpvExe_.wstring()), text::WideToUtf8(entryPath_.wstring()),
              videoArgs_.loop, videoArgs_.muted, text::WideToUtf8(videoArgs_.hwdec));
    return true;
}

void VideoPlayer::Shutdown()
{
    DetachAll();
    if (job_)
    {
        CloseHandle(job_);
        job_ = nullptr;
    }
    started_ = false;
    paused_ = false;
    volumeControlled_ = false;
    volume_ = 100;
    muted_ = false;
    mpvExe_.clear();
    entryPath_.clear();
    videoArgs_ = core::VideoArguments{};
}

void VideoPlayer::Attach(const DisplayTarget& target)
{
    if (!started_)
    {
        return;
    }
    // 同一显示器重复 Attach：先关闭旧条目
    for (auto it = entries_.begin(); it != entries_.end(); ++it)
    {
        if ((*it)->displayIndex == target.displayIndex)
        {
            CloseEntry(**it);
            entries_.erase(it);
            break;
        }
    }
    if (!target.hwnd || !IsWindow(target.hwnd))
    {
        log::Warn("VideoPlayer：显示器 {} 宿主窗口无效，跳过挂载", target.displayIndex);
        return;
    }

    std::unique_ptr<Entry> entry = SpawnEntry(target);
    if (!entry)
    {
        log::Error("VideoPlayer：启动 mpv 失败（display={}），保持演示动画兜底",
                   target.displayIndex);
        return;
    }
    entries_.push_back(std::move(entry));
}

void VideoPlayer::DetachAll()
{
    for (auto& entry : entries_)
    {
        CloseEntry(*entry);
    }
    entries_.clear();
}

bool VideoPlayer::HasActiveContent() const
{
    for (const auto& entry : entries_)
    {
        if (entry->state && entry->state->active.load())
        {
            return true;
        }
    }
    return false;
}

void VideoPlayer::SetPaused(bool paused, std::string_view reason)
{
    paused_ = paused;
    std::size_t sent = 0;
    for (auto& entry : entries_)
    {
        if (!entry->state)
        {
            continue;
        }
        // 写进共享状态，未连接的 mpv 连上后会立刻读到当前值
        entry->state->paused.store(paused);
        const bool written = WritePipeLine(
            *entry->state,
            paused ? "{\"command\":[\"set_property\",\"pause\",true]}\n"
                   : "{\"command\":[\"set_property\",\"pause\",false]}\n");
        if (written)
        {
            ++sent;
        }
    }
    log::Info("VideoPlayer 暂停状态：paused={}（原因：{}），通知 {} 个 mpv 实例", paused,
              reason.empty() ? std::string_view("无") : reason, sent);
}

void VideoPlayer::SetVolume(int volume, bool muted)
{
    volume = volume < 0 ? 0 : (volume > 100 ? 100 : volume);
    const bool changed = !volumeControlled_ || volume_ != volume || muted_ != muted;
    volumeControlled_ = true;
    volume_ = volume;
    muted_ = muted;
    if (!changed)
    {
        return;
    }
    std::size_t sent = 0;
    for (auto& entry : entries_)
    {
        if (!entry->state)
        {
            continue;
        }
        // 写进共享状态：未连接的 mpv 连上后会立刻读到当前值
        entry->state->volumeControlled.store(true);
        entry->state->volume.store(volume_);
        entry->state->muted.store(muted_);
        const bool okVolume = WritePipeLine(
            *entry->state, std::format("{{\"command\":[\"set_property\",\"volume\",{}]}}\n",
                                       volume_));
        const bool okMute = WritePipeLine(
            *entry->state,
            muted_ ? "{\"command\":[\"set_property\",\"mute\",true]}\n"
                   : "{\"command\":[\"set_property\",\"mute\",false]}\n");
        if (okVolume && okMute)
        {
            ++sent;
        }
    }
    log::Info("VideoPlayer 音量设置：volume={} muted={}，通知 {} 个 mpv 实例", volume_, muted_,
              sent);
}

std::unique_ptr<VideoPlayer::Entry> VideoPlayer::SpawnEntry(const DisplayTarget& target)
{
    auto entry = std::make_unique<Entry>();
    entry->displayIndex = target.displayIndex;
    entry->hwnd = target.hwnd;
    entry->rect = target.monitorRect;
    entry->state = std::make_shared<SharedState>();
    entry->state->stopEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    entry->state->readEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    entry->state->writeEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    entry->state->paused.store(paused_);
    entry->state->volumeControlled.store(volumeControlled_);
    entry->state->volume.store(volume_);
    entry->state->muted.store(muted_);
    if (!entry->state->stopEvent || !entry->state->readEvent || !entry->state->writeEvent)
    {
        log::Error("VideoPlayer：创建 IPC 事件对象失败：GetLastError={}", GetLastError());
        return nullptr;
    }

    // 每次 Spawn 使用唯一管道名：同一进程内重挂（Ctrl+Alt+R）不会撞名
    entry->pipeName = std::format(L"\\\\.\\pipe\\LivaPaperCore-mpv-{}-{}-{}",
                                  GetCurrentProcessId(), target.displayIndex, spawnCounter_++);

    const std::wstring commandLine = BuildCommandLine(*entry, target.hwnd);
    std::wstring mutableCommandLine = commandLine;  // CreateProcessW 可能改写缓冲区

    STARTUPINFOW si = {};
    si.cb = sizeof(si);
    PROCESS_INFORMATION pi = {};
    // CREATE_NO_WINDOW：不弹控制台窗口；CREATE_UNICODE_ENVIRONMENT：保证参数原样传递
    const BOOL created = CreateProcessW(
        mpvExe_.c_str(), mutableCommandLine.data(), nullptr, nullptr, FALSE,
        CREATE_NO_WINDOW | CREATE_UNICODE_ENVIRONMENT, nullptr, nullptr, &si, &pi);
    if (!created)
    {
        log::Error("VideoPlayer：CreateProcess 启动 mpv 失败（display={}）：GetLastError={}",
                   target.displayIndex, GetLastError());
        return nullptr;
    }
    CloseHandle(pi.hThread);
    entry->process = pi.hProcess;

    if (job_)
    {
        if (!AssignProcessToJobObject(job_, entry->process))
        {
            log::Warn("VideoPlayer：把 mpv 进程加入作业对象失败：GetLastError={}，"
                      "主进程异常退出时可能残留 mpv",
                      GetLastError());
        }
    }

    log::Info("mpv 启动：display={} pid={} cmd={}", target.displayIndex, pi.dwProcessId,
              text::WideToUtf8(commandLine));

    // 启动 IPC 线程（等待管道 → 连接 → 读取事件）
    try
    {
        entry->reader = std::thread(&VideoPlayer::PipeThreadMain, this, entry->state,
                                    entry->pipeName, target.displayIndex);
    }
    catch (const std::system_error& e)
    {
        log::Error("VideoPlayer：创建 IPC 线程失败（display={}）：{}，终止本次 mpv",
                   target.displayIndex, e.what());
        TerminateProcess(entry->process, 1);
        WaitForSingleObject(entry->process, 2000);
        CloseHandle(entry->process);
        entry->process = nullptr;
        return nullptr;
    }
    return entry;
}

std::wstring VideoPlayer::BuildCommandLine(const Entry& entry, HWND hwnd) const
{
    std::vector<std::wstring> args;
    args.push_back(mpvExe_.wstring());

    // 基础行为：忽略用户 mpv.conf/脚本，保证壁纸播放可预期
    args.push_back(L"--no-config");
    args.push_back(L"--load-scripts=no");
    args.push_back(L"--terminal=no");

    // 渲染：gpu VO + D3D11 呈现，硬解按壁纸包配置（默认 auto-safe）
    args.push_back(L"--vo=gpu");
    args.push_back(L"--gpu-context=d3d11");
    args.push_back(L"--hwdec=" + videoArgs_.hwdec);
    if (videoArgs_.loop)
    {
        args.push_back(L"--loop-file=inf");
    }
    const bool effectiveMuted = volumeControlled_ ? muted_ : videoArgs_.muted;
    args.push_back(effectiveMuted ? L"--mute=yes" : L"--mute=no");
    if (volumeControlled_)
    {
        args.push_back(L"--volume=" + std::to_wstring(volume_));
    }

    // 壁纸不需要任何界面元素；等比铺满裁切（类似 CSS object-fit: cover）
    args.push_back(L"--osd-level=0");
    args.push_back(L"--osc=no");
    args.push_back(L"--no-input-default-bindings");
    args.push_back(L"--no-input-terminal");
    args.push_back(L"--no-border");
    args.push_back(L"--panscan=1.0");

    // 嵌入宿主窗口：mpv 在 HWND 内创建子窗口并跟随其客户区大小
    args.push_back(std::format(L"--wid=0x{:X}", reinterpret_cast<std::uintptr_t>(hwnd)));
    args.push_back(L"--input-ipc-server=" + entry.pipeName);
    if (paused_)
    {
        // 重挂时如果处于暂停状态，新进程直接以暂停启动（IPC 连上后还会再同步一次）
        args.push_back(L"--pause=yes");
    }
    for (const std::wstring& extra : videoArgs_.extraArgs)
    {
        args.push_back(extra);
    }
    args.push_back(L"--");
    args.push_back(entryPath_.wstring());

    std::wstring commandLine;
    for (std::size_t i = 0; i < args.size(); ++i)
    {
        if (i > 0)
        {
            commandLine.push_back(L' ');
        }
        commandLine += QuoteArg(args[i]);
    }
    return commandLine;
}

void VideoPlayer::PipeThreadMain(std::shared_ptr<SharedState> state, std::wstring pipeName,
                                 std::size_t displayIndex)
{
    // 1) 等待 mpv 创建命名管道（最多 5 秒，期间可被 stopEvent 唤醒）
    HANDLE pipe = INVALID_HANDLE_VALUE;
    const ULONGLONG deadline = GetTickCount64() + 5000;
    while (!state->stop.load())
    {
        // FILE_FLAG_OVERLAPPED：异步读写，读线程阻塞等待数据时不会卡住 UI 线程写命令
        pipe = CreateFileW(pipeName.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr,
                           OPEN_EXISTING, FILE_FLAG_OVERLAPPED, nullptr);
        if (pipe != INVALID_HANDLE_VALUE)
        {
            break;
        }
        if (GetTickCount64() >= deadline)
        {
            log::Warn("VideoPlayer：连接 mpv IPC 超时（display={}），视频壁纸可能未启动",
                      displayIndex);
            return;
        }
        WaitForSingleObject(state->stopEvent, 20);
    }
    if (pipe == INVALID_HANDLE_VALUE)
    {
        return;  // 等待期间被要求停止
    }
    {
        std::lock_guard<std::mutex> lock(state->pipeMutex);
        state->pipe = pipe;
    }
    log::Info("VideoPlayer：已连接 mpv IPC（display={}）", displayIndex);

    // 2) 订阅关键属性并同步当前暂停状态
    WritePipeLine(*state, "{\"command\":[\"observe_property\",1,\"vo-configured\"]}\n");
    WritePipeLine(*state, "{\"command\":[\"observe_property\",2,\"pause\"]}\n");
    WritePipeLine(*state, "{\"command\":[\"observe_property\",3,\"core-idle\"]}\n");
    WritePipeLine(*state, state->paused.load()
                             ? "{\"command\":[\"set_property\",\"pause\",true]}\n"
                             : "{\"command\":[\"set_property\",\"pause\",false]}\n");
    if (state->volumeControlled.load())
    {
        WritePipeLine(*state,
                      std::format("{{\"command\":[\"set_property\",\"volume\",{}]}}\n",
                                  state->volume.load()));
        WritePipeLine(*state,
                      state->muted.load()
                          ? "{\"command\":[\"set_property\",\"mute\",true]}\n"
                          : "{\"command\":[\"set_property\",\"mute\",false]}\n");
    }

    // 3) 逐行读取事件：异步 ReadFile + 同时等待“数据到达”与“停止请求”
    std::string pending;
    // 本线程独占的读缓冲区与 OVERLAPPED（必须保证函数返回前 I/O 已完成，否则悬空指针）
    char buffer[4096];
    OVERLAPPED readOverlapped = {};
    readOverlapped.hEvent = state->readEvent;
    while (!state->stop.load())
    {
        ResetEvent(state->readEvent);
        DWORD bytes = 0;
        const BOOL ok = ReadFile(pipe, buffer, sizeof(buffer), &bytes, &readOverlapped);
        bool stopRequested = false;
        if (!ok)
        {
            if (GetLastError() != ERROR_IO_PENDING)
            {
                break;  // 管道断开/出错
            }
            HANDLE waits[2] = { state->readEvent, state->stopEvent };
            const DWORD waitResult = WaitForMultipleObjects(2, waits, FALSE, INFINITE);
            if (waitResult == WAIT_OBJECT_0 + 1)
            {
                stopRequested = true;
            }
            if (stopRequested || waitResult != WAIT_OBJECT_0)
            {
                // 取消尚未完成的读，并等它真正结束（确保 OVERLAPPED/缓冲区可以安全离开作用域）
                CancelIoEx(pipe, &readOverlapped);
                WaitForSingleObject(state->readEvent, INFINITE);
                break;
            }
            if (!GetOverlappedResult(pipe, &readOverlapped, &bytes, FALSE))
            {
                break;
            }
        }
        if (bytes == 0)
        {
            break;
        }
        pending.append(buffer, bytes);
        std::size_t newline = 0;
        while ((newline = pending.find('\n')) != std::string::npos)
        {
            std::string_view line(pending.data(), newline);
            if (!line.empty() && line.back() == '\r')
            {
                line.remove_suffix(1);
            }
            HandleIpcLine(*state, displayIndex, line);
            pending.erase(0, newline + 1);
        }
        if (pending.size() > 64 * 1024)
        {
            // 防御异常超长行（正常 mpv 事件都很短）
            pending.clear();
        }
    }

    // 4) 清理：管道断开意味着 mpv 退出或已结束
    if (state->active.exchange(false))
    {
        if (state->stop.load())
        {
            log::Info("VideoPlayer：mpv IPC 已断开（display={}）", displayIndex);
        }
        else
        {
            log::Warn("VideoPlayer：mpv 连接断开（display={}），回退演示动画", displayIndex);
        }
    }
    {
        std::lock_guard<std::mutex> lock(state->pipeMutex);
        if (state->pipe == pipe)
        {
            state->pipe = INVALID_HANDLE_VALUE;
        }
    }
    CloseHandle(pipe);
}

void VideoPlayer::HandleIpcLine(SharedState& state, std::size_t displayIndex,
                                std::string_view line)
{
    if (line.empty())
    {
        return;
    }
    json::Value message;
    json::ParseError parseError;
    if (!json::Parse(line, message, &parseError))
    {
        log::Warn("VideoPlayer：无法解析 mpv IPC 消息（display={}）：{}（{}）", displayIndex, line,
                  parseError.message);
        return;
    }
    if (!message.IsObject())
    {
        return;
    }

    const json::Value* event = message.Find("event");
    if (!event || !event->IsString())
    {
        // 命令回复：{"error":"success",...} / {"error":"..."}；仅失败时记录
        const json::Value* error = message.Find("error");
        if (error && error->IsString() && error->StringValue() != "success")
        {
            log::Warn("VideoPlayer：mpv 命令错误（display={}）：{}", displayIndex,
                      error->StringValue());
        }
        return;
    }

    const std::string& name = event->StringValue();
    if (name == "property-change")
    {
        const json::Value* prop = message.Find("name");
        const json::Value* data = message.Find("data");
        if (!prop || !prop->IsString())
        {
            return;
        }
        const std::string& propName = prop->StringValue();
        const bool hasBool = data && data->IsBool();
        if (propName == "vo-configured")
        {
            const bool configured = hasBool && data->BoolValue();
            state.active.store(configured);
            if (configured)
            {
                log::Info("VideoPlayer：mpv 视频输出就绪（display={}）", displayIndex);
            }
            else
            {
                log::Info("VideoPlayer：mpv 视频输出关闭（display={}）", displayIndex);
            }
        }
        else if (propName == "pause")
        {
            log::Info("VideoPlayer：mpv 回传 pause={}（display={}）",
                      hasBool && data->BoolValue(), displayIndex);
        }
        else if (propName == "core-idle" && hasBool && data->BoolValue())
        {
            log::Info("VideoPlayer：mpv core-idle=true（display={}）", displayIndex);
        }
    }
    else if (name == "start-file")
    {
        log::Info("VideoPlayer：mpv 开始加载文件（display={}）", displayIndex);
    }
    else if (name == "file-loaded")
    {
        log::Info("VideoPlayer：mpv 文件加载完成（display={}）", displayIndex);
    }
    else if (name == "end-file")
    {
        const json::Value* reason = message.Find("reason");
        const std::string reasonText =
            (reason && reason->IsString()) ? reason->StringValue() : std::string();
        if (reasonText == "error")
        {
            log::Error("VideoPlayer：mpv 播放错误（display={}），回退演示动画", displayIndex);
            state.active.store(false);
        }
        else
        {
            log::Info("VideoPlayer：mpv 结束文件（display={} reason={}）", displayIndex,
                      reasonText);
        }
    }
}

bool VideoPlayer::WritePipeLine(SharedState& state, std::string_view line)
{
    std::lock_guard<std::mutex> lock(state.pipeMutex);
    if (state.pipe == INVALID_HANDLE_VALUE || !state.pipe || !state.writeEvent)
    {
        return false;
    }
    // 异步写：命令很小，通常立即完成；最多等 500ms，避免 UI 线程被异常管道拖住
    ResetEvent(state.writeEvent);
    OVERLAPPED writeOverlapped = {};
    writeOverlapped.hEvent = state.writeEvent;
    DWORD written = 0;
    BOOL ok = WriteFile(state.pipe, line.data(), static_cast<DWORD>(line.size()), &written,
                        &writeOverlapped);
    if (!ok)
    {
        if (GetLastError() != ERROR_IO_PENDING)
        {
            return false;
        }
        const DWORD waitResult = WaitForSingleObject(state.writeEvent, 500);
        if (waitResult != WAIT_OBJECT_0)
        {
            // 取消未完成的写并等它结束，保证 writeOverlapped 离开作用域前 I/O 已完成
            CancelIoEx(state.pipe, &writeOverlapped);
            WaitForSingleObject(state.writeEvent, INFINITE);
            return false;
        }
        if (!GetOverlappedResult(state.pipe, &writeOverlapped, &written, FALSE))
        {
            return false;
        }
    }
    return written == line.size();
}

void VideoPlayer::CloseEntry(Entry& entry)
{
    const ULONGLONG closeStart = GetTickCount64();
    if (entry.state)
    {
        // 先请求 mpv 优雅退出（quit 命令），再通知等待线程停止，等一小会儿，超时再强杀
        const bool quitWritten = WritePipeLine(*entry.state, "{\"command\":[\"quit\"]}\n");
        if (entry.process)
        {
            log::Info("VideoPlayer：请求 mpv 退出（display={}，quit 已写入={}）",
                      entry.displayIndex, quitWritten);
        }
        entry.state->stop.store(true);
        if (entry.state->stopEvent)
        {
            SetEvent(entry.state->stopEvent);
        }
    }
    if (entry.process)
    {
        DWORD waitResult = WaitForSingleObject(entry.process, 300);
        if (waitResult == WAIT_TIMEOUT)
        {
            log::Warn("VideoPlayer：mpv 未在 300ms 内退出（display={}），强制结束",
                      entry.displayIndex);
            TerminateProcess(entry.process, 1);
            waitResult = WaitForSingleObject(entry.process, 2000);
            if (waitResult == WAIT_TIMEOUT)
            {
                log::Warn("VideoPlayer：TerminateProcess 后 mpv 仍未退出（display={}）",
                          entry.displayIndex);
            }
        }
        log::Info("VideoPlayer：mpv 进程已结束（display={}，耗时 {}ms）", entry.displayIndex,
                  GetTickCount64() - closeStart);
    }
    if (entry.reader.joinable())
    {
        // mpv 结束后管道会断开，ReadFile 自然返回；取消同步 I/O 作为保险
        CancelSynchronousIo(entry.reader.native_handle());
        entry.reader.join();
    }
    if (entry.process)
    {
        CloseHandle(entry.process);
        entry.process = nullptr;
    }
    if (entry.state && entry.state->stopEvent)
    {
        CloseHandle(entry.state->stopEvent);
        entry.state->stopEvent = nullptr;
    }
    log::Info("VideoPlayer：已关闭 mpv（display={}，总耗时 {}ms）", entry.displayIndex,
              GetTickCount64() - closeStart);
}

}  // namespace lwp::players
