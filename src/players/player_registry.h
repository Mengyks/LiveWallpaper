// ============================================================================
//  players/player_registry —— 按壁纸包 type 创建对应的 Player 实现
//
//  当前支持的类型：
//    "web"   → WebPlayer（WebView2 composition hosting，HTML/CSS/JS/视频页面）
//    "video" → VideoPlayer（mpv 子进程 --wid 渲染，本地视频文件）
//    "gif"   → VideoPlayer（复用 mpv 循环播放动图）
//    "image" → PicturePlayer（IDesktopWallpaper 设置系统桌面壁纸，静态图片）
//  后续 "scene" 等类型在这里注册即可，App 不需要改动。
// ============================================================================

#pragma once

#include "players/player.h"

#include <memory>
#include <string_view>

namespace lwp::players {

class PlayerRegistry
{
public:
    // 该类型是否有已注册的播放器实现
    static bool IsSupportedType(std::wstring_view type);

    // 创建播放器实例；未知类型返回 nullptr（调用方写日志并回退演示动画）
    static std::unique_ptr<Player> Create(std::wstring_view type);
};

}  // namespace lwp::players
