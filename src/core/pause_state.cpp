// ============================================================================
//  core/pause_state 实现
// ============================================================================

#include "core/pause_state.h"

namespace lwp::core {
namespace {

constexpr std::uint32_t MaskOf(PauseReason reason)
{
    return static_cast<std::uint32_t>(reason);
}

}  // namespace

bool PauseState::Has(PauseReason reason) const
{
    return (mask_ & MaskOf(reason)) != 0;
}

void PauseState::SetReason(PauseReason reason, bool active)
{
    if (active)
    {
        mask_ |= MaskOf(reason);
    }
    else
    {
        mask_ &= ~MaskOf(reason);
    }
}

const char* PauseState::ReasonName(PauseReason reason)
{
    switch (reason)
    {
    case PauseReason::User: return "user";
    case PauseReason::Fullscreen: return "fullscreen";
    case PauseReason::Battery: return "battery";
    case PauseReason::Locked: return "locked";
    case PauseReason::RemoteSession: return "remote";
    }
    return "unknown";
}

std::string PauseState::ReasonsString() const
{
    // 固定顺序，保证日志与协议输出稳定
    static constexpr PauseReason kOrder[] = {
        PauseReason::User,
        PauseReason::Fullscreen,
        PauseReason::Battery,
        PauseReason::Locked,
        PauseReason::RemoteSession,
    };
    std::string out;
    for (const PauseReason reason : kOrder)
    {
        if (!Has(reason))
        {
            continue;
        }
        if (!out.empty())
        {
            out.push_back(',');
        }
        out += ReasonName(reason);
    }
    return out;
}

}  // namespace lwp::core
