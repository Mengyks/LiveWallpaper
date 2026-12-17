#pragma once

#include <format>
#include <string>
#include <string_view>
#include <utility>

namespace lwp::log {

enum class Level
{
    Info,
    Warn,
    Error,
};

// 初始化日志：创建 %LOCALAPPDATA%\LiveWallpaper\logs\app.log，超过 1 MiB 时轮转为 app.old.log
void Init();

// 关闭日志（进程退出前调用）
void Shutdown();

// 当前日志文件路径；未初始化时为空
const std::wstring& FilePath();

void Write(Level level, std::string_view message);

template <typename... Args>
void Info(std::format_string<Args...> fmt, Args&&... args)
{
    Write(Level::Info, std::format(fmt, std::forward<Args>(args)...));
}

template <typename... Args>
void Warn(std::format_string<Args...> fmt, Args&&... args)
{
    Write(Level::Warn, std::format(fmt, std::forward<Args>(args)...));
}

template <typename... Args>
void Error(std::format_string<Args...> fmt, Args&&... args)
{
    Write(Level::Error, std::format(fmt, std::forward<Args>(args)...));
}

}  // namespace lwp::log
