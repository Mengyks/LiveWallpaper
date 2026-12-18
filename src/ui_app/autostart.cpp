// ============================================================================
//  ui_app/autostart 实现
// ============================================================================

#include "ui_app/autostart.h"

#include "common/log.h"
#include "common/text.h"

#include <windows.h>

#include <format>
#include <vector>

namespace mslwp::ui {

namespace log = lwp::log;

namespace {

constexpr wchar_t kRunKey[] = L"Software\\Microsoft\\Windows\\CurrentVersion\\Run";
constexpr wchar_t kApprovedKey[] =
    L"Software\\Microsoft\\Windows\\CurrentVersion\\Explorer\\StartupApproved\\Run";
constexpr wchar_t kValueName[] = L"MSLiveWallpaper";

// Task Manager / 设置里的“启动应用”开关把禁用状态写在 StartupApproved\Run：
// 12 字节二进制数据，首字节第 0 位为 1 表示被禁用（0x02 启用 / 0x03 禁用）。
bool IsDisabledInStartupApproved()
{
    HKEY key = nullptr;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, kApprovedKey, 0, KEY_QUERY_VALUE, &key) != ERROR_SUCCESS)
    {
        return false;
    }
    BYTE data[64] = {};
    DWORD size = sizeof(data);
    DWORD type = 0;
    const LSTATUS status =
        RegQueryValueExW(key, kValueName, nullptr, &type, data, &size);
    RegCloseKey(key);
    if (status != ERROR_SUCCESS || size < 1)
    {
        return false;
    }
    return (data[0] & 1u) != 0;
}

bool DeleteStartupApprovedValue()
{
    HKEY key = nullptr;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, kApprovedKey, 0, KEY_SET_VALUE, &key) != ERROR_SUCCESS)
    {
        return true;  // 键不存在：没有禁用记录，无需删除
    }
    const LSTATUS status = RegDeleteValueW(key, kValueName);
    RegCloseKey(key);
    return status == ERROR_SUCCESS || status == ERROR_FILE_NOT_FOUND;
}

}  // namespace

bool IsAutoStartEnabled()
{
    HKEY key = nullptr;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, kRunKey, 0, KEY_QUERY_VALUE, &key) != ERROR_SUCCESS)
    {
        return false;
    }
    DWORD type = 0;
    DWORD size = 0;
    const LSTATUS status = RegQueryValueExW(key, kValueName, nullptr, &type, nullptr, &size);
    RegCloseKey(key);
    if (status != ERROR_SUCCESS || size == 0 || (type != REG_SZ && type != REG_EXPAND_SZ))
    {
        return false;
    }
    return !IsDisabledInStartupApproved();
}

bool SetAutoStartEnabled(bool enabled, const std::filesystem::path& exePath, std::string& error)
{
    error.clear();
    if (!enabled)
    {
        HKEY key = nullptr;
        if (RegOpenKeyExW(HKEY_CURRENT_USER, kRunKey, 0, KEY_SET_VALUE, &key) == ERROR_SUCCESS)
        {
            const LSTATUS status = RegDeleteValueW(key, kValueName);
            RegCloseKey(key);
            if (status != ERROR_SUCCESS && status != ERROR_FILE_NOT_FOUND)
            {
                error = std::format("删除开机自启动项失败（错误码 {}）", status);
                return false;
            }
        }
        DeleteStartupApprovedValue();
        log::Info("开机自启动已关闭（已删除 HKCU Run 启动项）");
        return true;
    }

    if (exePath.empty())
    {
        error = "当前程序路径无效，无法设置开机自启动";
        return false;
    }
    const std::wstring command = L"\"" + exePath.wstring() + L"\" --autostart";
    HKEY key = nullptr;
    LSTATUS status = RegCreateKeyExW(HKEY_CURRENT_USER, kRunKey, 0, nullptr, 0, KEY_SET_VALUE,
                                     nullptr, &key, nullptr);
    if (status != ERROR_SUCCESS)
    {
        error = std::format("打开注册表启动项失败（错误码 {}）", status);
        return false;
    }
    const DWORD bytes = static_cast<DWORD>((command.size() + 1) * sizeof(wchar_t));
    status = RegSetValueExW(key, kValueName, 0, REG_SZ,
                            reinterpret_cast<const BYTE*>(command.c_str()), bytes);
    RegCloseKey(key);
    if (status != ERROR_SUCCESS)
    {
        error = std::format("写入开机自启动项失败（错误码 {}）", status);
        return false;
    }
    // 若之前被任务管理器禁用过，清掉禁用标记，让新写入的启动项生效
    DeleteStartupApprovedValue();
    log::Info("开机自启动已开启：{}", lwp::text::WideToUtf8(command));
    return true;
}

}  // namespace mslwp::ui
