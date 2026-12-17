// ============================================================================
//  players/player_registry 实现 —— 类型字符串到播放器类的简单分派
// ============================================================================

#include "players/player_registry.h"

#include "common/log.h"
#include "common/text.h"
#include "players/video/video_player.h"
#include "players/web/web_player.h"

namespace lwp::players {

bool PlayerRegistry::IsSupportedType(std::wstring_view type)
{
    return type == L"web" || type == L"video";
}

std::unique_ptr<Player> PlayerRegistry::Create(std::wstring_view type)
{
    if (type == L"web")
    {
        return std::make_unique<WebPlayer>();
    }
    if (type == L"video")
    {
        return std::make_unique<VideoPlayer>();
    }
    log::Warn("PlayerRegistry：不支持的壁纸类型 \"{}\"", text::WideToUtf8(type));
    return nullptr;
}

}  // namespace lwp::players
