// ============================================================================
//  ui_app/core_client 实现
// ============================================================================

#include "ui_app/core_client.h"

#include "common/log.h"

#include <system_error>
#include <utility>

namespace mslwp::ui {

namespace log = lwp::log;

namespace {

std::wstring QuoteArg(const std::wstring& arg)
{
    if (!arg.empty() && arg.find_first_of(L" \t\"") == std::wstring::npos)
    {
        return arg;
    }
    std::wstring out;
    out.push_back(L'"');
    unsigned backslashes = 0;
    for (const wchar_t c : arg)
    {
        if (c == L'\\')
        {
            ++backslashes;
        }
        else if (c == L'"')
        {
            out.append(backslashes * 2 + 1, L'\\');
            out.push_back(L'"');
            backslashes = 0;
        }
        else
        {
            out.append(backslashes, L'\\');
            backslashes = 0;
            out.push_back(c);
        }
    }
    out.append(backslashes * 2, L'\\');
    out.push_back(L'"');
    return out;
}

}  // namespace

CoreClient::~CoreClient()
{
    Shutdown();
}

void CoreClient::CloseHandles()
{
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
}

bool CoreClient::Start(const std::filesystem::path& exePath, const std::wstring& wallpaperArg,
                       std::string& error)
{
    // 清理上一次的读取线程与句柄（正常退出后由上层重新拉起）
    if (reader_.joinable())
    {
        reader_.join();
    }
    CloseHandles();
    running_.store(false);
    stopping_.store(false);
    error.clear();

    if (exePath.empty() || !std::filesystem::is_regular_file(exePath))
    {
        error = "找不到核心程序：" + exePath.string();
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
        error = "创建标准输入管道失败";
        return false;
    }
    if (!CreatePipe(&stdoutRead, &stdoutWrite, &sa, 0))
    {
        CloseHandle(stdinRead);
        CloseHandle(stdinWrite);
        error = "创建标准输出管道失败";
        return false;
    }
    HANDLE nulWrite = CreateFileW(L"NUL", GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, &sa,
                                  OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (nulWrite == INVALID_HANDLE_VALUE)
    {
        nulWrite = nullptr;
    }
    // 父进程侧句柄不需要被继承
    SetHandleInformation(stdinWrite, HANDLE_FLAG_INHERIT, 0);
    SetHandleInformation(stdoutRead, HANDLE_FLAG_INHERIT, 0);

    std::wstring commandLine = QuoteArg(exePath.wstring());
    commandLine += L" --managed";
    if (!wallpaperArg.empty())
    {
        commandLine += L" --wallpaper ";
        commandLine += QuoteArg(wallpaperArg);
    }

    STARTUPINFOW si{};
    si.cb = sizeof(si);
    si.dwFlags = STARTF_USESTDHANDLES | STARTF_USESHOWWINDOW;
    si.wShowWindow = SW_HIDE;
    si.hStdInput = stdinRead;
    si.hStdOutput = stdoutWrite;
    si.hStdError = nulWrite ? nulWrite : stdoutWrite;

    PROCESS_INFORMATION pi{};
    std::wstring mutableCmd = commandLine;
    const std::wstring workDir = exePath.parent_path().wstring();
    const BOOL ok = CreateProcessW(exePath.c_str(), mutableCmd.data(), nullptr, nullptr, TRUE,
                                   CREATE_NO_WINDOW | CREATE_UNICODE_ENVIRONMENT, nullptr,
                                   workDir.c_str(), &si, &pi);
    // 子进程已经拿到自己的句柄副本，父进程关闭这些端
    CloseHandle(stdinRead);
    CloseHandle(stdoutWrite);
    if (nulWrite)
    {
        CloseHandle(nulWrite);
    }
    if (!ok)
    {
        const DWORD err = GetLastError();
        CloseHandle(stdinWrite);
        CloseHandle(stdoutRead);
        error = "启动核心程序失败：GetLastError=" + std::to_string(err);
        return false;
    }
    CloseHandle(pi.hThread);

    process_ = pi.hProcess;
    stdinWrite_ = stdinWrite;
    stdoutRead_ = stdoutRead;

    // 作业对象：UI 进程退出（或崩溃）时系统结束核心进程，避免残留壁纸
    job_ = CreateJobObjectW(nullptr, nullptr);
    if (job_)
    {
        JOBOBJECT_EXTENDED_LIMIT_INFORMATION info{};
        info.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
        SetInformationJobObject(job_, JobObjectExtendedLimitInformation, &info, sizeof(info));
        AssignProcessToJobObject(job_, process_);
    }

    log::Info("核心服务已启动：pid={}（{}）", pi.dwProcessId, wallpaperArg.empty()
                                                               ? std::string("默认壁纸")
                                                               : std::string("已指定当前壁纸"));
    running_.store(true);
    try
    {
        reader_ = std::thread(&CoreClient::ReaderMain, this);
    }
    catch (const std::system_error& e)
    {
        error = "创建核心读取线程失败";
        log::Error("核心服务读取线程启动失败：{}", e.what());
        TerminateProcess(process_, 1);
        CloseHandles();
        running_.store(false);
        return false;
    }
    return true;
}

bool CoreClient::Send(const std::string& jsonLine)
{
    if (!stdinWrite_)
    {
        return false;
    }
    std::string line = jsonLine;
    line.push_back('\n');
    std::lock_guard<std::mutex> lock(writeMutex_);
    std::size_t offset = 0;
    while (offset < line.size())
    {
        DWORD written = 0;
        const DWORD chunk = static_cast<DWORD>(line.size() - offset);
        if (!WriteFile(stdinWrite_, line.data() + offset, chunk, &written, nullptr) || written == 0)
        {
            return false;
        }
        offset += written;
    }
    return true;
}

void CoreClient::ReaderMain()
{
    std::string pending;
    char buffer[4096];
    for (;;)
    {
        DWORD bytesRead = 0;
        if (!ReadFile(stdoutRead_, buffer, sizeof(buffer), &bytesRead, nullptr) || bytesRead == 0)
        {
            break;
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
            if (eventSink_)
            {
                eventSink_(EventKind::Line, line);
            }
        }
        if (pending.size() > 1024 * 1024)
        {
            pending.clear();
        }
    }
    running_.store(false);
    if (!stopping_.load() && eventSink_)
    {
        eventSink_(EventKind::Exited, std::string());
    }
}

void CoreClient::Shutdown()
{
    if (!process_ && !reader_.joinable() && !stdinWrite_ && !stdoutRead_ && !job_)
    {
        running_.store(false);
        stopping_.store(false);
        return;
    }
    const bool wasRunning = running_.load() || process_ != nullptr;
    stopping_.store(true);
    if (stdinWrite_)
    {
        const std::string line = "{\"type\":\"shutdown\"}\n";
        std::lock_guard<std::mutex> lock(writeMutex_);
        DWORD written = 0;
        WriteFile(stdinWrite_, line.data(), static_cast<DWORD>(line.size()), &written, nullptr);
    }
    if (process_)
    {
        if (WaitForSingleObject(process_, 2000) != WAIT_OBJECT_0)
        {
            log::Warn("核心服务未在 2 秒内退出，强制结束");
            TerminateProcess(process_, 0);
            WaitForSingleObject(process_, 1000);
        }
    }
    if (stdinWrite_)
    {
        CloseHandle(stdinWrite_);
        stdinWrite_ = nullptr;
    }
    if (reader_.joinable())
    {
        reader_.join();
    }
    CloseHandles();
    running_.store(false);
    stopping_.store(false);
    if (wasRunning)
    {
        log::Info("核心服务已停止");
    }
}

}  // namespace mslwp::ui
