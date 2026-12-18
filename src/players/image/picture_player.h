// ============================================================================
//  players/image/picture_player —— 静态图片壁纸播放器（Player 接口的 "image" 实现）
//
//  实现方式（方案 A，与 Lively 的 PictureWinAPI 相同）：
//    不创建 RenderHost 交换链/子窗口，直接调用 Windows Shell 的 IDesktopWallpaper
//    COM 接口把图片设为系统桌面壁纸（DesktopWallpaperPosition::Fill，等比铺满裁切）。
//    优点：零常驻 CPU/内存；系统原生支持多显示器/分辨率适配；程序退出后图片仍作为
//    Windows 桌面壁纸保留（与 Lively 一致，不恢复原壁纸）。
//
//  与宿主的关系：
//    Start() 成功即把 active_ 置 true；App::OnRenderTimer 看到 HasActiveContent()
//    后隐藏底层演示动画 visual（宿主窗口无内容时透出下层 WorkerW 绘制的系统壁纸）。
//    暂停/恢复对静态图片无意义，SetPaused 只记录状态；不接收鼠标/键盘输入。
//
//  后续若需要无系统壁纸副作用或动效（视差/缩放/GIF 逐帧），可替换为自研 WIC+D3D11
//  的图片渲染器；壁纸包与 UI 侧接口保持不变。
// ============================================================================

#pragma once

#include "players/player.h"

#include <shobjidl_core.h>
#include <wrl/client.h>

#include <filesystem>
#include <string_view>

namespace lwp::players {

class PicturePlayer final : public Player
{
public:
    PicturePlayer() = default;
    ~PicturePlayer() override;  // 析构时释放 COM 引用（不恢复系统壁纸）

    PicturePlayer(const PicturePlayer&) = delete;
    PicturePlayer& operator=(const PicturePlayer&) = delete;

    const wchar_t* Type() const override { return L"image"; }

    // 校验图片文件并通过 IDesktopWallpaper 设置为系统桌面壁纸（Fill）。
    // 失败返回 false（App 回退演示动画并上报错误）。
    bool Start(const core::WallpaperPackage& package) override;

    // 静态图片由系统壁纸显示，不需要按显示器挂载额外资源
    void Attach(const DisplayTarget& target) override;

    // 宿主窗口重建/卸载时保持系统壁纸不变
    void DetachAll() override;

    // 释放 COM 引用（幂等）；系统壁纸保持为当前图片
    void Shutdown() override;

    // 静态图片暂停无视觉变化，仅记录状态以保持接口语义一致
    void SetPaused(bool paused, std::string_view reason = {}) override;
    bool IsPaused() const override { return paused_; }

    // Start 成功设置系统壁纸后返回 true（App 据此隐藏演示动画）
    bool HasActiveContent() const override { return active_; }

private:
    std::filesystem::path imagePath_;
    Microsoft::WRL::ComPtr<IDesktopWallpaper> desktopWallpaper_;
    bool active_ = false;
    bool paused_ = false;
};

}  // namespace lwp::players
