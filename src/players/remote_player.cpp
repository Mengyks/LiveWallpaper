// ============================================================================
//  players/remote_player 实现
// ============================================================================

#include "players/remote_player.h"

#include "common/json.h"
#include "common/log.h"
#include "common/text.h"
#include "players/player_ipc.h"

#include <algorithm>
#include <format>
#include <system_error>
#include <utility>

namespace lwp::players {
namespace {

constexpr wchar_t kMsgClassName[] = L"LWPPlayerClientMsgWindow";
constexpr UINT kMsgChildLine = WM_APP + 21;    // 读取线程：子进程有新事件行
constexpr UINT kMsgChildExited = WM_APP + 22;  // 读取线程：子进程 stdout 关闭/退出
constexpr int kMaxRestartAttempts = 5;         // 连续崩溃重启上限（超过后保持演示动画）
constexpr ULONGLONG kStableUptimeMs = 30000;   // 存活超过该时长视为稳定，重置退避计数
constexpr DWORD kShutdownWaitMs = 1500;        // Shutdown 等待子进程优雅退出的时间
constexpr std::size_t kMaxDroppableQueue = 256;  // 音频/鼠标移动等高频率可丢弃命令的积压上限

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

std::filesystem::path SelfExecutablePath()
{
    wchar_t buffer[32768];
    const DWORD length = GetModuleFileNameW(nullptr, buffer, 32768);
    if (length == 0 || length >= 32768)
    {
        return {};
    }
    return std::filesystem::path(std::wstring(buffer, length));
}

}  // namespace

RemotePlayer::RemotePlayer() = default;

RemotePlayer::~RemotePlayer()
{
    Shutdown();
}

bool RemotePlayer::IsSupportedType(std::wstring_view type)
{
    return type == L"web" || type == L"video" || type == L"gif" || type == L"image";
}

bool RemotePlayer::EnsureMsgWindow()
{
    if (msgHwnd_ && IsWindow(msgHwnd_))
    {
        return true;
    }
    WNDCLASSEXW wc = {};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = &RemotePlayer::MsgWndProc;
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.lpszClassName = kMsgClassName;
    if (!RegisterClassExW(&wc) && GetLastError() != ERROR_CLASS_ALREADY_EXISTS)
    {
        log::Error("RemotePlayer：注册消息窗口类失败：GetLastError={}", GetLastError());
        return false;
    }
    msgHwnd_ = CreateWindowExW(0, kMsgClassName, L"", 0, 0, 0, 0, 0, HWND_MESSAGE, nullptr,
                               GetModuleHandleW(nullptr), this);
    if (!msgHwnd_)
    {
        log::Error("RemotePlayer：创建消息窗口失败：GetLastError={}", GetLastError());
        return false;
    }
    return true;
}

void RemotePlayer::DestroyMsgWindow()
{
    if (msgHwnd_)
    {
        if (IsWindow(msgHwnd_))
        {
            DestroyWindow(msgHwnd_);
        }
        msgHwnd_ = nullptr;
    }
}

bool RemotePlayer::Start(const core::WallpaperPackage& package)
{
    if (hasPackage_)
    {
        return true;  // 幂等：同一个代理只启动一次；切换壁纸由新 RemotePlayer 负责
    }
    if (!IsSupportedType(package.type))
    {
        log::Warn("PlayerRegistry：不支持的壁纸类型 \"{}\"", text::WideToUtf8(package.type));
        return false;
    }
    package_ = package;
    type_ = package.type;
    acceptsPointer_ = package.HasPermission(L"pointer");
    acceptsKeyboard_ = package.HasPermission(L"keyboard");
    systemAudioAllowed_ = package.HasPermission(L"system-audio");
    paused_ = false;
    pauseReasons_.clear();
    frameLimitFps_ = 30;
    hasVolume_ = false;
    volume_ = 100;
    muted_ = false;
    hasProperties_ = false;
    propertyValues_.clear();
    hasSystemState_ = false;
    lastSystemState_ = core::SystemState{};
    active_.store(false);
    childStartFailed_ = false;
    restartPending_ = false;
    restartExhausted_ = false;
    restartAttempts_ = 0;
    attachments_.clear();

    if (!EnsureMsgWindow())
    {
        return false;
    }
    std::string error;
    if (!SpawnChild(error))
    {
        log::Error("RemotePlayer：启动播放器子进程失败：{}", error);
        return false;
    }
    hasPackage_ = true;
    SendStartAndState();
    log::Info("播放器子进程：已启动（pid={}，壁纸类型={}，壁纸={}）", childPid_,
              text::WideToUtf8(package_.type), text::WideToUtf8(package_.id));
    return true;
}

bool RemotePlayer::SpawnChild(std::string& error)
{
    error.clear();
    const std::filesystem::path exePath = SelfExecutablePath();
    if (exePath.empty() || !std::filesystem::is_regular_file(exePath))
    {
        error = "找不到当前程序路径";
        return false;
    }

    SECURITY_ATTRIBUTES sa{};
    sa.nLength = sizeof(sa);
    sa.bInheritHandle = TRUE;

    HANDLE stdinRead = nullptr;
    HANDLE stdinWrite = nullptr;
    HANDLE stdoutRead = nullptr;
    HANDLE stdoutWrite = nullptr;
    if (!CreatePipe(&stdinRead, &stdinWrite, &sa, 0))
    {
        error = "创建子进程标准输入管道失败：GetLastError=" + std::to_string(GetLastError());
        return false;
    }
    if (!CreatePipe(&stdoutRead, &stdoutWrite, &sa, 0))
    {
        CloseHandle(stdinRead);
        CloseHandle(stdinWrite);
        error = "创建子进程标准输出管道失败：GetLastError=" + std::to_string(GetLastError());
        return false;
    }
    HANDLE nulWrite = CreateFileW(L"NUL", GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, &sa,
                                  OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (nulWrite == INVALID_HANDLE_VALUE)
    {
        nulWrite = nullptr;
    }
    SetHandleInformation(stdinWrite, HANDLE_FLAG_INHERIT, 0);
    SetHandleInformation(stdoutRead, HANDLE_FLAG_INHERIT, 0);

    std::wstring commandLine = QuoteArg(exePath.wstring());
    commandLine += L" --player-host";

    STARTUPINFOW si{};
    si.cb = sizeof(si);
    si.dwFlags = STARTF_USESTDHANDLES | STARTF_USESHOWWINDOW;
    si.wShowWindow = SW_HIDE;
    si.hStdInput = stdinRead;
    si.hStdOutput = stdoutWrite;
    si.hStdError = nulWrite ? nulWrite : stdoutWrite;

    PROCESS_INFORMATION pi{};
    std::wstring mutableCommandLine = commandLine;
    const std::wstring workDir = exePath.parent_path().wstring();
    const BOOL created = CreateProcessW(exePath.c_str(), mutableCommandLine.data(), nullptr,
                                        nullptr, TRUE,
                                        CREATE_NO_WINDOW | CREATE_UNICODE_ENVIRONMENT, nullptr,
                                        workDir.c_str(), &si, &pi);
    CloseHandle(stdinRead);
    CloseHandle(stdoutWrite);
    if (nulWrite)
    {
        CloseHandle(nulWrite);
    }
    if (!created)
    {
        const DWORD err = GetLastError();
        CloseHandle(stdinWrite);
        CloseHandle(stdoutRead);
        error = "CreateProcess 启动 --player-host 失败：GetLastError=" + std::to_string(err);
        return false;
    }
    CloseHandle(pi.hThread);

    process_ = pi.hProcess;
    childPid_ = pi.dwProcessId;
    stdinWrite_ = stdinWrite;
    stdoutRead_ = stdoutRead;

    // 作业对象：核心退出/崩溃时连带结束播放器子进程及其派生的 mpv/WebView2 浏览器进程；
    // 子进程崩溃重启前也通过 TerminateJobObject 清理残留子孙进程。
    job_ = CreateJobObjectW(nullptr, nullptr);
    if (job_)
    {
        JOBOBJECT_EXTENDED_LIMIT_INFORMATION info{};
        info.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
        if (!SetInformationJobObject(job_, JobObjectExtendedLimitInformation, &info, sizeof(info)))
        {
            log::Warn("RemotePlayer：设置播放器作业对象失败：GetLastError={}", GetLastError());
        }
        if (!AssignProcessToJobObject(job_, process_))
        {
            log::Warn("RemotePlayer：将播放器子进程加入作业对象失败：GetLastError={}（"
                      "由 stdin 关闭兜底退出）", GetLastError());
        }
    }
    else
    {
        log::Warn("RemotePlayer：创建播放器作业对象失败：GetLastError={}", GetLastError());
    }

    stopping_.store(false);
    active_.store(false);
    childStartFailed_ = false;
    childStartTick_ = GetTickCount64();
    {
        std::lock_guard<std::mutex> lock(outMutex_);
        outQueue_.clear();
        writerStop_ = false;
        writerBroken_ = false;
    }
    {
        std::lock_guard<std::mutex> lock(eventMutex_);
        pendingEvents_.clear();
    }

    try
    {
        reader_ = std::thread(&RemotePlayer::ReaderMain, this);
        writer_ = std::thread(&RemotePlayer::WriterMain, this);
    }
    catch (const std::system_error& e)
    {
        error = std::string("创建播放器 IPC 线程失败：") + e.what();
        log::Error("RemotePlayer：{}", error);
        // 设置 stopping_ 避免读取线程上报退出；先结束子进程让管道关闭，再回收线程
        stopping_.store(true);
        if (job_)
        {
            TerminateJobObject(job_, 1);
        }
        if (process_)
        {
            TerminateProcess(process_, 1);
            WaitForSingleObject(process_, 1000);
        }
        if (reader_.joinable())
        {
            reader_.join();
        }
        if (writer_.joinable())
        {
            {
                std::lock_guard<std::mutex> lock(outMutex_);
                writerStop_ = true;
            }
            outCv_.notify_all();
            if (writer_.native_handle())
            {
                CancelSynchronousIo(writer_.native_handle());
            }
            writer_.join();
        }
        if (process_)
        {
            CloseHandle(process_);
            process_ = nullptr;
        }
        if (job_)
        {
            CloseHandle(job_);
            job_ = nullptr;
        }
        if (stdinWrite_)
        {
            CloseHandle(stdinWrite_);
            stdinWrite_ = nullptr;
        }
        if (stdoutRead_)
        {
            CloseHandle(stdoutRead_);
            stdoutRead_ = nullptr;
        }
        return false;
    }
    return true;
}

void RemotePlayer::CleanupChildIo(bool killProcessTree)
{
    // 1) 确保子进程及其派生进程全部结束（管道写端/读端随之关闭，解除可能阻塞的 I/O）
    if (killProcessTree)
    {
        if (job_)
        {
            TerminateJobObject(job_, 1);
        }
        else if (process_)
        {
            TerminateProcess(process_, 1);
        }
        if (process_)
        {
            WaitForSingleObject(process_, 1000);
        }
    }
    // 2) 停止写入线程：先通知退出；若仍阻塞在 WriteFile（进程已死时通常立刻失败），
    //    用 CancelSynchronousIo 取消后再 join
    {
        std::lock_guard<std::mutex> lock(outMutex_);
        writerStop_ = true;
    }
    outCv_.notify_all();
    if (writer_.joinable())
    {
        if (writer_.native_handle())
        {
            CancelSynchronousIo(writer_.native_handle());
        }
        writer_.join();
    }
    // 3) 读取线程：进程结束/管道破裂后会自然退出（轮询 PeekNamedPipe，不会永久阻塞）
    if (reader_.joinable())
    {
        reader_.join();
    }
    // 4) 关闭句柄
    if (stdinWrite_)
    {
        CloseHandle(stdinWrite_);
        stdinWrite_ = nullptr;
    }
    if (stdoutRead_)
    {
        CloseHandle(stdoutRead_);
        stdoutRead_ = nullptr;
    }
    if (process_)
    {
        CloseHandle(process_);
        process_ = nullptr;
    }
    if (job_)
    {
        CloseHandle(job_);
        job_ = nullptr;
    }
    childPid_ = 0;
    {
        std::lock_guard<std::mutex> lock(outMutex_);
        outQueue_.clear();
        writerStop_ = false;
        writerBroken_ = false;
    }
}

void RemotePlayer::Shutdown()
{
    const bool hadChild = process_ != nullptr || hasPackage_;
    stopping_.store(true);
    restartPending_ = false;
    restartExhausted_ = false;
    if (process_)
    {
        // 先请求子进程优雅退出（播放器 Shutdown → 关闭 WebView2/mpv/窗口），
        // 超时则强制结束整个进程树
        json::Value cmd = json::Value::MakeObject({});
        cmd.Set("type", json::Value::MakeString("shutdown"));
        QueueJson(cmd);
        WaitForSingleObject(process_, kShutdownWaitMs);
        if (job_)
        {
            TerminateJobObject(job_, 1);  // 清理可能残留的 WebView2/mpv 子孙进程
        }
        else if (WaitForSingleObject(process_, 0) == WAIT_TIMEOUT)
        {
            TerminateProcess(process_, 1);
        }
        WaitForSingleObject(process_, 1000);
    }
    CleanupChildIo(false);
    {
        std::lock_guard<std::mutex> lock(eventMutex_);
        pendingEvents_.clear();
    }
    DestroyMsgWindow();
    active_.store(false);
    hasPackage_ = false;
    attachments_.clear();
    package_ = core::WallpaperPackage{};
    type_.clear();
    if (hadChild)
    {
        log::Info("播放器子进程已停止");
    }
}

void RemotePlayer::Attach(const DisplayTarget& target)
{
    SavedAttach saved;
    saved.displayIndex = target.displayIndex;
    saved.hostHwnd = target.hwnd;
    saved.monitorRect = target.monitorRect;
    attachments_[target.displayIndex] = saved;
    if (ChannelOpen())
    {
        SendAttachCommand(saved);
    }
}

void RemotePlayer::DetachAll()
{
    attachments_.clear();
    active_.store(false);
    if (ChannelOpen())
    {
        json::Value cmd = json::Value::MakeObject({});
        cmd.Set("type", json::Value::MakeString("detachAll"));
        QueueJson(cmd);
    }
}

void RemotePlayer::SetPaused(bool paused, std::string_view reason)
{
    paused_ = paused;
    pauseReasons_.assign(reason);
    if (!ChannelOpen())
    {
        return;
    }
    json::Value cmd = json::Value::MakeObject({});
    cmd.Set("type", json::Value::MakeString("setPaused"));
    cmd.Set("paused", json::Value::MakeBool(paused));
    cmd.Set("reason", json::Value::MakeString(pauseReasons_));
    QueueJson(cmd);
}

void RemotePlayer::SetVolume(int volume, bool muted)
{
    volume = std::clamp(volume, 0, 100);
    hasVolume_ = true;
    volume_ = volume;
    muted_ = muted;
    if (!ChannelOpen())
    {
        return;
    }
    json::Value cmd = json::Value::MakeObject({});
    cmd.Set("type", json::Value::MakeString("setVolume"));
    cmd.Set("volume", json::Value::MakeNumber(volume_));
    cmd.Set("muted", json::Value::MakeBool(muted_));
    QueueJson(cmd);
}

void RemotePlayer::SetFrameLimit(int fps)
{
    if (fps < 0)
    {
        fps = 0;
    }
    frameLimitFps_ = fps;
    if (!ChannelOpen())
    {
        return;
    }
    json::Value cmd = json::Value::MakeObject({});
    cmd.Set("type", json::Value::MakeString("setFrameLimit"));
    cmd.Set("fps", json::Value::MakeNumber(fps));
    QueueJson(cmd);
}

void RemotePlayer::OnInput(const InputEvent& event)
{
    if (!ChannelOpen())
    {
        return;
    }
    json::Value cmd = json::Value::MakeObject({});
    cmd.Set("type", json::Value::MakeString("onInput"));
    cmd.Set("event", ipc::InputEventToJson(event));
    const bool droppable = event.type == InputEvent::Type::MouseMove ||
                           event.type == InputEvent::Type::Leave;
    QueueJson(cmd, droppable);
}

void RemotePlayer::OnPropertiesChanged(const core::PropertyValues& values)
{
    hasProperties_ = true;
    propertyValues_ = values;
    if (!ChannelOpen())
    {
        return;
    }
    json::Value cmd = json::Value::MakeObject({});
    cmd.Set("type", json::Value::MakeString("properties"));
    cmd.Set("values", ipc::PropertyValuesToJson(values));
    QueueJson(cmd);
}

void RemotePlayer::OnAudioFrame(const core::AudioFrame& frame)
{
    if (!ChannelOpen() || !systemAudioAllowed_)
    {
        return;  // 只有声明 system-audio 权限的壁纸才需要频谱数据
    }
    json::Value cmd = json::Value::MakeObject({});
    cmd.Set("type", json::Value::MakeString("audio"));
    cmd.Set("frame", ipc::AudioFrameToJson(frame));
    QueueJson(cmd, /*droppable=*/true);
}

void RemotePlayer::OnSystemState(const core::SystemState& state)
{
    hasSystemState_ = true;
    lastSystemState_ = state;
    if (!ChannelOpen())
    {
        return;
    }
    json::Value cmd = json::Value::MakeObject({});
    cmd.Set("type", json::Value::MakeString("system"));
    cmd.Set("state", ipc::SystemStateToJson(state));
    QueueJson(cmd);
}

void RemotePlayer::OnWatchdog()
{
    if (restartPending_ && GetTickCount64() >= nextRestartTick_)
    {
        RestartNow();
    }
    if (ChannelOpen())
    {
        // 转发看门狗给子进程：WebPlayer 用它兜底确保组合托管顶层窗口保持
        // WS_EX_TRANSPARENT（否则全屏 WebView2 窗口会盖住桌面命中）
        json::Value cmd = json::Value::MakeObject({});
        cmd.Set("type", json::Value::MakeString("watchdog"));
        QueueJson(cmd);
    }
}

void RemotePlayer::SendStartAndState()
{
    if (!ChannelOpen())
    {
        return;
    }
    json::Value start = json::Value::MakeObject({});
    start.Set("type", json::Value::MakeString("start"));
    start.Set("package", ipc::PackageToJson(package_));
    QueueJson(start);

    json::Value fps = json::Value::MakeObject({});
    fps.Set("type", json::Value::MakeString("setFrameLimit"));
    fps.Set("fps", json::Value::MakeNumber(frameLimitFps_));
    QueueJson(fps);

    if (hasVolume_)
    {
        json::Value volume = json::Value::MakeObject({});
        volume.Set("type", json::Value::MakeString("setVolume"));
        volume.Set("volume", json::Value::MakeNumber(volume_));
        volume.Set("muted", json::Value::MakeBool(muted_));
        QueueJson(volume);
    }
    json::Value paused = json::Value::MakeObject({});
    paused.Set("type", json::Value::MakeString("setPaused"));
    paused.Set("paused", json::Value::MakeBool(paused_));
    paused.Set("reason", json::Value::MakeString(pauseReasons_));
    QueueJson(paused);
    if (hasProperties_)
    {
        json::Value properties = json::Value::MakeObject({});
        properties.Set("type", json::Value::MakeString("properties"));
        properties.Set("values", ipc::PropertyValuesToJson(propertyValues_));
        QueueJson(properties);
    }
    if (hasSystemState_)
    {
        json::Value system = json::Value::MakeObject({});
        system.Set("type", json::Value::MakeString("system"));
        system.Set("state", ipc::SystemStateToJson(lastSystemState_));
        QueueJson(system);
    }
    for (const auto& [index, saved] : attachments_)
    {
        (void)index;
        SendAttachCommand(saved);
    }
}

void RemotePlayer::SendAttachCommand(const SavedAttach& attach)
{
    json::Value cmd = json::Value::MakeObject({});
    cmd.Set("type", json::Value::MakeString("attach"));
    cmd.Set("display", json::Value::MakeNumber(static_cast<double>(attach.displayIndex)));
    cmd.Set("hostHwnd",
            json::Value::MakeString(std::to_string(reinterpret_cast<std::uintptr_t>(attach.hostHwnd))));
    cmd.Set("left", json::Value::MakeNumber(attach.monitorRect.left));
    cmd.Set("top", json::Value::MakeNumber(attach.monitorRect.top));
    cmd.Set("width", json::Value::MakeNumber(attach.monitorRect.right - attach.monitorRect.left));
    cmd.Set("height", json::Value::MakeNumber(attach.monitorRect.bottom - attach.monitorRect.top));
    QueueJson(cmd);
}

void RemotePlayer::QueueJson(const json::Value& doc, bool droppable)
{
    QueueLine(json::Serialize(doc), droppable);
}

void RemotePlayer::QueueLine(std::string line, bool droppable)
{
    if (line.empty())
    {
        return;
    }
    line.push_back('\n');
    {
        std::lock_guard<std::mutex> lock(outMutex_);
        if (writerStop_ || writerBroken_)
        {
            return;
        }
        if (droppable && outQueue_.size() >= kMaxDroppableQueue)
        {
            return;  // 子进程繁忙时丢弃过期的频谱/鼠标移动帧，避免内存积压
        }
        outQueue_.push_back(std::move(line));
    }
    outCv_.notify_one();
}

void RemotePlayer::DrainChildEvents()
{
    std::vector<std::string> lines;
    {
        std::lock_guard<std::mutex> lock(eventMutex_);
        while (!pendingEvents_.empty())
        {
            lines.push_back(std::move(pendingEvents_.front()));
            pendingEvents_.pop_front();
        }
    }
    for (const std::string& line : lines)
    {
        OnChildEvent(line);
    }
}

void RemotePlayer::OnChildEvent(const std::string& line)
{
    json::Value doc;
    json::ParseError parseError;
    if (!json::Parse(line, doc, &parseError) || !doc.IsObject())
    {
        log::Warn("[player] 无法解析子进程事件（{}）：{}", parseError.message, line.substr(0, 160));
        return;
    }
    const json::Value* typeValue = doc.Find("type");
    if (!typeValue || !typeValue->IsString())
    {
        return;
    }
    const std::string& type = typeValue->StringValue();
    if (type == "log")
    {
        const json::Value* levelValue = doc.Find("level");
        const json::Value* textValue = doc.Find("text");
        if (!textValue || !textValue->IsString())
        {
            return;
        }
        log::Level level = log::Level::Info;
        if (levelValue && levelValue->IsString())
        {
            if (levelValue->StringValue() == "warn") level = log::Level::Warn;
            else if (levelValue->StringValue() == "error") level = log::Level::Error;
        }
        log::Write(level, "[player] " + textValue->StringValue());
        return;
    }
    if (type == "started")
    {
        log::Info("播放器子进程：播放器初始化完成（type={}）", text::WideToUtf8(type_));
        return;
    }
    if (type == "startFailed")
    {
        const json::Value* message = doc.Find("message");
        const std::string text = message && message->IsString() ? message->StringValue()
                                                                 : std::string("未知错误");
        childStartFailed_ = true;
        active_.store(false);
        log::Error("播放器子进程：播放器启动失败：{}", text);
        return;
    }
    if (type == "active")
    {
        const json::Value* activeValue = doc.Find("active");
        if (!activeValue || !activeValue->IsBool())
        {
            return;
        }
        const bool next = activeValue->BoolValue();
        if (active_.exchange(next) != next)
        {
            if (next)
            {
                log::Info("播放器子进程：内容已生效");
            }
            else
            {
                log::Info("播放器子进程：内容不可用（回退演示动画）");
            }
        }
        return;
    }
    if (type == "window")
    {
        const json::Value* display = doc.Find("display");
        const json::Value* hwnd = doc.Find("hwnd");
        log::Info("播放器子进程：渲染窗口已创建（display={} hwnd={}）",
                  display && display->IsNumber() ? static_cast<int>(display->NumberValue()) : -1,
                  hwnd && hwnd->IsString() ? hwnd->StringValue() : std::string("?"));
        return;
    }
    if (type == "error")
    {
        const json::Value* context = doc.Find("context");
        const json::Value* message = doc.Find("message");
        log::Error("播放器子进程错误（{}）：{}",
                   context && context->IsString() ? context->StringValue() : std::string("player"),
                   message && message->IsString() ? message->StringValue() : std::string());
        return;
    }
}

void RemotePlayer::OnChildExited()
{
    if (stopping_.load() || !hasPackage_)
    {
        return;
    }
    DWORD exitCode = 0;
    if (process_)
    {
        WaitForSingleObject(process_, 300);
        GetExitCodeProcess(process_, &exitCode);
    }
    log::Error("播放器子进程意外退出（exitCode={}），回退演示动画并准备重启", exitCode);
    active_.store(false);
    CleanupChildIo(/*killProcessTree=*/true);
    if (childStartFailed_)
    {
        restartExhausted_ = true;
        return;  // 启动失败已记录错误，不再反复重启
    }
    ScheduleRestartAfterCrash();
}

void RemotePlayer::ScheduleRestartAfterCrash()
{
    const ULONGLONG uptime = GetTickCount64() - childStartTick_;
    if (uptime >= kStableUptimeMs)
    {
        restartAttempts_ = 0;  // 之前稳定运行过，重置退避计数
    }
    if (restartAttempts_ >= kMaxRestartAttempts)
    {
        restartExhausted_ = true;
        restartPending_ = false;
        log::Error("播放器子进程连续异常退出 {} 次，停止自动重启（保持演示动画兜底）",
                   restartAttempts_);
        return;
    }
    ++restartAttempts_;
    const ULONGLONG delay =
        std::min<ULONGLONG>(5000, 500ULL * (1ULL << (restartAttempts_ - 1)));
    restartPending_ = true;
    nextRestartTick_ = GetTickCount64() + delay;
    log::Warn("播放器子进程将在 {} ms 后自动重启（第 {} 次）", delay, restartAttempts_);
}

void RemotePlayer::RestartNow()
{
    restartPending_ = false;
    if (!hasPackage_ || stopping_.load() || restartExhausted_)
    {
        return;
    }
    std::string error;
    if (!SpawnChild(error))
    {
        log::Error("播放器子进程重启失败：{}，回退演示动画", error);
        active_.store(false);
        ScheduleRestartAfterCrash();
        return;
    }
    SendStartAndState();
    log::Info("播放器子进程已重启（pid={}，第 {} 次），已重发当前壁纸与状态", childPid_,
              restartAttempts_);
}

void RemotePlayer::ReaderMain()
{
    std::string pending;
    char buffer[4096];
    for (;;)
    {
        DWORD available = 0;
        if (!PeekNamedPipe(stdoutRead_, nullptr, 0, nullptr, &available, nullptr))
        {
            break;  // 子进程 stdout 写端关闭（退出/崩溃）
        }
        if (available == 0)
        {
            Sleep(8);
            continue;
        }
        DWORD bytesRead = 0;
        if (!ReadFile(stdoutRead_, buffer, sizeof(buffer), &bytesRead, nullptr) || bytesRead == 0)
        {
            const DWORD err = GetLastError();
            if (err == ERROR_BROKEN_PIPE || err == ERROR_PIPE_NOT_CONNECTED ||
                err == ERROR_INVALID_HANDLE || err == ERROR_NO_DATA)
            {
                break;
            }
            Sleep(8);
            continue;
        }
        pending.append(buffer, bytesRead);
        std::size_t newline = 0;
        while ((newline = pending.find('\n')) != std::string::npos)
        {
            std::string line = pending.substr(0, newline);
            pending.erase(0, newline + 1);
            if (!line.empty() && line.back() == '\r')
            {
                line.pop_back();
            }
            if (line.empty())
            {
                continue;
            }
            {
                std::lock_guard<std::mutex> lock(eventMutex_);
                pendingEvents_.push_back(std::move(line));
            }
            if (msgHwnd_)
            {
                PostMessageW(msgHwnd_, kMsgChildLine, 0, 0);
            }
        }
        if (pending.size() > 4 * 1024 * 1024)
        {
            pending.clear();  // 异常超长行保护
        }
    }
    if (!stopping_.load() && msgHwnd_)
    {
        PostMessageW(msgHwnd_, kMsgChildExited, 0, 0);
    }
}

void RemotePlayer::WriterMain()
{
    for (;;)
    {
        std::string line;
        {
            std::unique_lock<std::mutex> lock(outMutex_);
            outCv_.wait(lock, [this] { return writerStop_ || !outQueue_.empty(); });
            if (writerStop_ && outQueue_.empty())
            {
                break;
            }
            if (writerStop_)
            {
                outQueue_.clear();
                break;
            }
            line = std::move(outQueue_.front());
            outQueue_.pop_front();
        }
        DWORD written = 0;
        const BOOL ok = WriteFile(stdinWrite_, line.data(), static_cast<DWORD>(line.size()),
                                  &written, nullptr);
        if (!ok || written != line.size())
        {
            std::lock_guard<std::mutex> lock(outMutex_);
            writerBroken_ = true;
            outQueue_.clear();
            break;
        }
    }
}

LRESULT CALLBACK RemotePlayer::MsgWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam)
{
    if (msg == WM_NCCREATE)
    {
        auto* cs = reinterpret_cast<CREATESTRUCTW*>(lParam);
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(cs->lpCreateParams));
        return TRUE;
    }
    auto* self = reinterpret_cast<RemotePlayer*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    if (self)
    {
        return self->WndProc(hwnd, msg, wParam, lParam);
    }
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

LRESULT RemotePlayer::WndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam)
{
    switch (msg)
    {
    case kMsgChildLine:
        DrainChildEvents();
        return 0;
    case kMsgChildExited:
        DrainChildEvents();
        OnChildExited();
        return 0;
    default:
        return DefWindowProcW(hwnd, msg, wParam, lParam);
    }
}

}  // namespace lwp::players
