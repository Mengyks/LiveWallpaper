// ============================================================================
//  common/log —— 最简文件日志
//
//  为什么不用 OutputDebugString / 控制台：
//    - 本程序是 GUI 子系统（WIN32 可执行文件），默认没有控制台；
//    - 桌面挂载在后台运行，出问题时需要一份能事后查看的持续记录。
//
//  特点：
//    - 输出到 %LOCALAPPDATA%\LiveWallpaper\logs\app.log（UTF-8、带毫秒时间戳）
//    - 单文件超过 1 MiB 时自动轮转为 app.old.log（只保留一份旧日志）
//    - 每条日志写完立即 flush，进程崩溃也不丢最后几行；日志量很小，性能无压力
//    - Write() 内部加互斥锁；当前所有调用都在 UI 线程，锁是给未来多线程留的安全边界
//
//  用法（C++20 std::format 风格，直接写格式化串）：
//    lwp::log::Info("壁纸已挂载：{} 台显示器，结构={}", count, "raised");
//    lwp::log::Warn("注册热键失败：GetLastError={}", err);
// ============================================================================

#pragma once

#include <format>
#include <functional>
#include <string>
#include <string_view>
#include <utility>

namespace lwp::log {

enum class Level
{
    Info,   // 正常生命周期节点（启动、挂载成功、导航完成、退出）
    Warn,   // 可恢复的小问题（热键被占用、Shell 尚未就绪、z 序被重排）
    Error   // 真正的错误（D3D 初始化失败、WebView2 加载失败、设备丢失）
};

// 初始化日志：创建 %LOCALAPPDATA%\LiveWallpaper\logs\app.log，超过 1 MiB 时轮转为 app.old.log
void Init();

// 同 Init，但把日志目录的应用名换成 appFolder（如 L"MSLiveWallpaper" →
// %LOCALAPPDATA%\MSLiveWallpaper\logs\app.log）。给独立 UI 进程用，避免和核心服务日志混在一起。
void InitForApp(std::wstring_view appFolder);

// 同 InitForApp，但日志文件名可指定（如 L"player.log"）。播放器子进程用独立文件，
// 避免多个进程同时写 app.log 交错。
void InitForAppFile(std::wstring_view appFolder, std::wstring_view fileName);

// 日志旁路接收器（可选）：每条日志写出时同时回调（不改变文件写入）。
// 播放器子进程用它把日志经 IPC 转发给核心，统一写入核心日志便于排查。
using Sink = std::function<void(Level, std::string_view)>;
void SetSink(Sink sink);

// 关闭日志（进程退出前调用），会 flush 并关闭文件
void Shutdown();

// 当前日志文件路径；未初始化时为空（调试/测试时可用）
const std::wstring& FilePath();

// 底层写入函数：拼时间戳 + 级别标签 + 内容，加锁写文件并 flush
void Write(Level level, std::string_view message);

// 三个便捷模板：std::format_string 会在编译期检查 "{}" 占位符数量/格式串类型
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
