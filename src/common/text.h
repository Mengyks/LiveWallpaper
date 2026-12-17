// ============================================================================
//  common/text —— 字符串编码转换小工具（UTF-16 宽字符 ↔ UTF-8）
//
//  为什么需要它：
//    - Win32 API 用 UTF-16 宽字符（std::wstring）；
//    - 日志、JSON（wallpaper.json、mpv IPC）用 UTF-8（std::string）；
//    - 各种模块之间传递路径/名称时在这两种编码间来回转换。
//  所有函数都是纯函数、无状态，放在头文件里 inline 即可。
// ============================================================================

#pragma once

#include <windows.h>

#include <string>
#include <string_view>

namespace lwp::text {

// 宽字符（UTF-16）→ UTF-8；空串返回空串
inline std::string WideToUtf8(std::wstring_view text)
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

// UTF-8 → 宽字符（UTF-16）；空串返回空串
inline std::wstring Utf8ToWide(std::string_view text)
{
    if (text.empty())
    {
        return {};
    }
    const int size = MultiByteToWideChar(
        CP_UTF8, 0, text.data(), static_cast<int>(text.size()), nullptr, 0);
    if (size <= 0)
    {
        return {};
    }
    std::wstring out(static_cast<size_t>(size), L'\0');
    MultiByteToWideChar(
        CP_UTF8, 0, text.data(), static_cast<int>(text.size()), out.data(), size);
    return out;
}

}  // namespace lwp::text
