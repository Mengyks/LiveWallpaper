// ============================================================================
//  core/host_state —— 宿主服务（Step 3）共享的数据类型
//
//  AudioBus（系统音频频谱）、SystemBus（系统状态）、PropertyStore（壁纸属性）
//  与 Player 事件入口之间传递的轻量快照结构；不依赖 Windows 头文件。
// ============================================================================

#pragma once

#include "common/json.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <map>
#include <string>

namespace lwp::core {

// 音频频谱段数：20Hz~16kHz 对数分频，128 段
constexpr std::size_t kAudioBandCount = 128;

// 一帧音频频谱（每项归一化到 [0,1]；静音时接近 0）
struct AudioFrame
{
    std::array<float, kAudioBandCount> bands{};
};

// 壁纸属性当前值：属性键 → JSON 值
//   slider  → number
//   checkbox→ bool
//   color/dropdown/text/file → string
using PropertyValues = std::map<std::string, json::Value>;

// 系统状态快照：既用于自动暂停规则，也作为协议 v2 的 system 事件数据源
struct SystemState
{
    // 时间（本地时间 + UTC 信息）
    std::int64_t unixMs = 0;       // Unix 时间戳（毫秒）
    int utcOffsetMinutes = 0;      // 本地时区相对 UTC 的分钟数（如 UTC+8 → 480）
    int year = 0;
    int month = 0;                 // 1..12
    int day = 0;                   // 1..31
    int hour = 0;                  // 0..23
    int minute = 0;                // 0..59
    int second = 0;                // 0..59
    int weekday = 0;               // 0=周日 .. 6=周六（与 SYSTEMTIME 一致）

    // 电源/电池
    bool onAcPower = true;         // true=接交流电；false=电池供电
    bool hasBattery = false;
    int batteryPercent = -1;       // 0..100；-1 表示未知
    bool charging = false;

    // 显示（主显示器，物理像素）
    int monitorCount = 0;
    int primaryWidth = 0;
    int primaryHeight = 0;
    int dpi = 96;
    double scale = 1.0;            // dpi / 96

    // 会话与规则状态
    bool sessionLocked = false;        // 会话锁定（锁屏）
    bool remoteSession = false;        // 远程桌面会话
    bool fullscreenAppActive = false;  // 前台存在覆盖整块显示器的全屏应用
};

}  // namespace lwp::core
