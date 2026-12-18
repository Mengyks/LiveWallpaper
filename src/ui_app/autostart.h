// ============================================================================
//  ui_app/autostart —— 开机自启动（当前用户注册表 Run 启动项）
//
//  写入：HKCU\Software\Microsoft\Windows\CurrentVersion\Run
//        值名 MSLiveWallpaper，数据为 "<exe 完整路径>" --autostart
//        （--autostart 启动时主窗口隐藏到托盘，核心壁纸服务照常启动）
//  读取：Run 值存在且未被 StartupApproved\Run 标记为禁用（Task Manager 禁用会写该值）
//  无需管理员权限；只对当前 Windows 用户生效。
// ============================================================================

#pragma once

#include <filesystem>
#include <string>

namespace mslwp::ui {

bool IsAutoStartEnabled();
// 返回是否写入/删除成功；失败时 error 为中文原因（UTF-8）
bool SetAutoStartEnabled(bool enabled, const std::filesystem::path& exePath, std::string& error);

}  // namespace mslwp::ui
