// ============================================================================
//  players/player_registry 实现 —— 类型字符串到播放器类的简单分派
// ============================================================================

#include "players/player_registry.h"

#include "common/log.h"
#include "common/text.h"
#include "players/image/picture_player.h"
#include "players/video/video_player.h"
#include "players/web/web_player.h"

namespace lwp::players {

bool PlayerRegistry::IsSupportedType(std::wstring_view type)
{
    return type == L"web" || type == L"video" || type == L"image" || type == L"gif";
}

std::unique_ptr<Player> PlayerRegistry::Create(std::wstring_view type)
{
    if (type == L"web")
    {
        return std::make_unique<WebPlayer>();
    }
    if (type == L"video" || type == L"gif")
    {
        // GIF / 动图复用 mpv 子进程播放器（Lively 默认同样用 mpv 播放 GIF）
        return std::make_unique<VideoPlayer>();
    }
    if (type == L"image")
    {
        // 静态图片：IDesktopWallpaper 系统壁纸（零常驻开销）
        return std::make_unique<PicturePlayer>();
    }
    log::Warn("PlayerRegistry：不支持的壁纸类型 \"{}\"", text::WideToUtf8(type));
    return nullptr;
}

}  // namespace lwp::players
