// ============================================================================
//  players/image/picture_player 实现 —— IDesktopWallpaper 系统壁纸
// ============================================================================

#include "players/image/picture_player.h"

#include "common/log.h"
#include "common/text.h"

#include <windows.h>
#include <shobjidl.h>

#include <system_error>

namespace lwp::players {

namespace log = lwp::log;

PicturePlayer::~PicturePlayer()
{
    Shutdown();
}

bool PicturePlayer::Start(const core::WallpaperPackage& package)
{
    Shutdown();
    imagePath_ = package.EntryPath();

    std::error_code ec;
    if (!std::filesystem::is_regular_file(imagePath_, ec))
    {
        log::Warn("PicturePlayer：静态图片文件不存在：{}",
                  text::WideToUtf8(imagePath_.wstring()));
        return false;
    }

    Microsoft::WRL::ComPtr<IDesktopWallpaper> wallpaper;
    HRESULT hr = CoCreateInstance(CLSID_DesktopWallpaper, nullptr, CLSCTX_ALL,
                                  IID_PPV_ARGS(&wallpaper));
    if (FAILED(hr) || !wallpaper)
    {
        log::Warn("PicturePlayer：创建 IDesktopWallpaper 失败（hr=0x{:08X}）",
                  static_cast<unsigned>(hr));
        return false;
    }

    // Fill = 等比铺满并裁切（相当于视频/页面的 cover）
    hr = wallpaper->SetPosition(DWPOS_FILL);
    if (FAILED(hr))
    {
        log::Warn("PicturePlayer：设置壁纸缩放方式失败（hr=0x{:08X}），继续设置图片",
                  static_cast<unsigned>(hr));
    }
    hr = wallpaper->SetWallpaper(nullptr, imagePath_.c_str());
    if (FAILED(hr))
    {
        log::Warn("PicturePlayer：设置系统壁纸失败（hr=0x{:08X}）：{}",
                  static_cast<unsigned>(hr), text::WideToUtf8(imagePath_.wstring()));
        return false;
    }

    desktopWallpaper_ = wallpaper;
    active_ = true;
    log::Info("静态图片壁纸已设置为系统壁纸（IDesktopWallpaper）：{}",
              text::WideToUtf8(imagePath_.wstring()));
    return true;
}

void PicturePlayer::Attach(const DisplayTarget& target)
{
    (void)target;
}

void PicturePlayer::DetachAll()
{
    // 系统壁纸不需要随桌面宿主窗口卸载而改变
}

void PicturePlayer::Shutdown()
{
    desktopWallpaper_.Reset();
    active_ = false;
}

void PicturePlayer::SetPaused(bool paused, std::string_view reason)
{
    (void)reason;
    paused_ = paused;
}

}  // namespace lwp::players
