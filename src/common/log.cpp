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

std::string WideToUtf8(std::wstring_view text)
{
    if (text.empty())
    {
        return {};
    }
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
            return;
        }

        const std::filesystem::path dir = LogDirectory();
        std::error_code ec;
        std::filesystem::create_directories(dir, ec);

        const std::filesystem::path path = dir / L"app.log";
        std::error_code sizeEc;
        const auto size = std::filesystem::file_size(path, sizeEc);
        if (!sizeEc && size > 1024 * 1024)
        {
            const std::filesystem::path old = dir / L"app.old.log";
            std::filesystem::remove(old, ec);
            std::filesystem::rename(path, old, ec);
        }

        g_file.open(path, std::ios::app | std::ios::binary);
        g_path = path.wstring();
        pathText = g_path;
        g_ready = true;
    }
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
        return;
    }

    SYSTEMTIME st = {};
    GetLocalTime(&st);
    char ts[32];
    std::snprintf(ts, sizeof(ts), "%04u-%02u-%02u %02u:%02u:%02u.%03u",
                  static_cast<unsigned>(st.wYear), static_cast<unsigned>(st.wMonth),
                  static_cast<unsigned>(st.wDay), static_cast<unsigned>(st.wHour),
                  static_cast<unsigned>(st.wMinute), static_cast<unsigned>(st.wSecond),
                  static_cast<unsigned>(st.wMilliseconds));

    g_file << ts << " [" << LevelTag(level) << "] " << message << "\r\n";
    g_file.flush();
}

}  // namespace lwp::log
