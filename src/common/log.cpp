// ============================================================================
//  common/log 实现
//
//  内部状态（文件级静态变量，进程内只有一份日志）：
//    g_mutex  保护 g_file / g_ready 的互斥锁
//    g_file   日志文件流，追加模式二进制打开（'\n'/'\r\n' 由我们手动控制）
//    g_path   日志文件完整路径（宽字符）
//    g_ready  Init 是否已完成
// ============================================================================

#include "common/log.h"

#include <windows.h>

#include <cstdio>
#include <filesystem>
#include <fstream>
#include <mutex>

namespace lwp::log {
namespace {

std::mutex g_mutex;
std::ofstream g_file;
std::wstring g_path;
bool g_ready = false;

// 把枚举级别转成日志里的短标签
const char* LevelTag(Level level)
{
    switch (level)
    {
    case Level::Info:
        return "INFO";
    case Level::Warn:
        return "WARN";
    case Level::Error:
        return "ERROR";
    }
    return "INFO";
}

// 宽字符串（Win32 路径/文件名）转 UTF-8，写日志文件时统一使用 UTF-8 编码
std::string WideToUtf8(std::wstring_view text)
{
    if (text.empty())
    {
        return {};
    }
    // 第一次调用只取所需长度
    const int size = WideCharToMultiByte(
        CP_UTF8, 0, text.data(), static_cast<int>(text.size()), nullptr, 0, nullptr, nullptr);
    if (size <= 0)
    {
        return {};
    }
    std::string out(static_cast<size_t>(size), '\0');
    WideCharToMultiByte(
        CP_UTF8, 0, text.data(), static_cast<int>(text.size()), out.data(), size, nullptr, nullptr);
    return out;
}

// 计算日志目录：
//   首选 %LOCALAPPDATA%\LiveWallpaper\logs（每个用户独立，不需要管理员权限；不入库）
//   拿不到环境变量时退回系统临时目录
std::filesystem::path LogDirectory()
{
    wchar_t buf[MAX_PATH];
    const DWORD n = GetEnvironmentVariableW(L"LOCALAPPDATA", buf, MAX_PATH);
    if (n > 0 && n < MAX_PATH)
    {
        return std::filesystem::path(buf) / L"LiveWallpaper" / L"logs";
    }

    wchar_t tmp[MAX_PATH];
    const DWORD m = GetTempPathW(MAX_PATH, tmp);
    return std::filesystem::path(m > 0 ? tmp : L".") / L"LiveWallpaper" / L"logs";
}

}  // namespace

void Init()
{
    std::wstring pathText;
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        if (g_ready)
        {
            return;  // 防重复初始化
        }

        // 1) 创建日志目录（已存在则什么也不做）
        const std::filesystem::path dir = LogDirectory();
        std::error_code ec;
        std::filesystem::create_directories(dir, ec);

        // 2) 简单轮转：当前日志超过 1 MiB 就改名成 app.old.log，重新开新文件
        const std::filesystem::path path = dir / L"app.log";
        std::error_code sizeEc;
        const auto size = std::filesystem::file_size(path, sizeEc);
        if (!sizeEc && size > 1024 * 1024)
        {
            const std::filesystem::path old = dir / L"app.old.log";
            std::filesystem::remove(old, ec);
            std::filesystem::rename(path, old, ec);
        }

        // 3) 追加方式打开（保留上次运行的历史，方便对比重启前后日志）
        g_file.open(path, std::ios::app | std::ios::binary);
        g_path = path.wstring();
        pathText = g_path;
        g_ready = true;
    }

    // 注意：Info() 会再次进入 Write() 拿同一把锁，所以必须在释放锁之后再调用，
    // 否则非递归 mutex 会死锁。
    Info("日志已启动：{}", WideToUtf8(pathText));
}

void Shutdown()
{
    std::lock_guard<std::mutex> lock(g_mutex);
    if (g_file.is_open())
    {
        g_file.flush();
        g_file.close();
    }
    g_ready = false;
}

const std::wstring& FilePath()
{
    return g_path;
}

void Write(Level level, std::string_view message)
{
    std::lock_guard<std::mutex> lock(g_mutex);
    if (!g_ready || !g_file.is_open())
    {
        return;  // 未初始化或打开失败：静默丢弃，不影响主程序
    }

    // 本地时间戳：YYYY-MM-DD HH:MM:SS.mmm
    SYSTEMTIME st = {};
    GetLocalTime(&st);
    char ts[32];
    std::snprintf(ts, sizeof(ts), "%04u-%02u-%02u %02u:%02u:%02u.%03u",
                  static_cast<unsigned>(st.wYear), static_cast<unsigned>(st.wMonth),
                  static_cast<unsigned>(st.wDay), static_cast<unsigned>(st.wHour),
                  static_cast<unsigned>(st.wMinute), static_cast<unsigned>(st.wSecond),
                  static_cast<unsigned>(st.wMilliseconds));

    // 一行格式：[时间] [级别] 内容\r\n
    // 每行写完立即 flush：日志量小，换来崩溃时也能看到最后现场
    g_file << ts << " [" << LevelTag(level) << "] " << message << "\r\n";
    g_file.flush();
}

}  // namespace lwp::log
