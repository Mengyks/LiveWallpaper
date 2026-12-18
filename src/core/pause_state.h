// ============================================================================
//  core/pause_state —— 暂停原因聚合（Step 3）
//
//  背景：壁纸暂停不再只由手动热键控制，而可能同时来自多个原因：
//    - User          ：Ctrl+Alt+P 手动暂停
//    - Fullscreen    ：前台全屏/最大化/大面积遮挡应用（覆盖整屏或 ≥85% 显示器面积）
//    - Battery       ：电池供电（未接电源）
//    - Locked        ：会话锁定/锁屏
//    - RemoteSession ：远程桌面会话
//  PauseState 用位掩码保存当前生效的原因：**任一原因存在即暂停**；
//  原因解除后若已无其他原因，才恢复播放。App 在原因变化时把聚合结果
//  （paused + 逗号分隔原因列表）交给 Player::SetPaused，由播放器同步到内容：
//    - WebPlayer：协议 v2 state 事件（含 reasons 数组），暂停期间停止推送音频频谱
//    - VideoPlayer：经 IPC 暂停/恢复 mpv
//    - InputRouter：暂停期间不转发鼠标输入
// ============================================================================

#pragma once

#include <cstdint>
#include <string>

namespace lwp::core {

// 暂停原因（位掩码；任一原因存在即暂停）
enum class PauseReason : std::uint32_t
{
    User = 1u << 0,           // Ctrl+Alt+P 手动暂停
    Fullscreen = 1u << 1,     // 前台全屏/最大化/大面积遮挡应用
    Battery = 1u << 2,        // 电池供电（未接电源）
    Locked = 1u << 3,         // 会话锁定/锁屏
    RemoteSession = 1u << 4,  // 远程桌面会话
};

class PauseState
{
public:
    PauseState() = default;

    // 某个暂停原因当前是否生效
    bool Has(PauseReason reason) const;

    // 设置某个暂停原因生效/解除（重复设置无副作用）
    void SetReason(PauseReason reason, bool active);

    // 任一原因存在即暂停
    bool IsPaused() const { return mask_ != 0; }

    // 原始位掩码（调试/协议扩展用）
    std::uint32_t Mask() const { return mask_; }

    // 当前生效原因，按固定顺序用逗号拼接（如 "user,fullscreen"；未暂停返回空串）。
    // 用作 Player::SetPaused 的 reason 参数与协议 state.reasons 的来源。
    std::string ReasonsString() const;

    // 单个原因的标识字符串（"user"/"fullscreen"/"battery"/"locked"/"remote"）
    static const char* ReasonName(PauseReason reason);

private:
    std::uint32_t mask_ = 0;
};

}  // namespace lwp::core
