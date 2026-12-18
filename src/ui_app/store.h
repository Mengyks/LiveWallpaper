// ============================================================================
//  ui_app/store —— MSLiveWallpaper UI 原型的壁纸库与持久化状态
//
//  负责：
//    - 解析应用目录（内置壁纸库、用户导入壁纸库、缩略图缓存、设置文件）
//    - 扫描壁纸包（复用 core::WallpaperPackage 的清单校验）
//    - 保存/读取 %APPDATA%\MSLiveWallpaper\settings.json：
//        主题、当前应用壁纸、暂停、音量、静音、每个壁纸的属性值、壁纸库位置
//    - 校验/规范化属性值（slider/color/dropdown/checkbox/text/file）
//    - 导入本地壁纸包目录或单个文件（图片/GIF/视频/HTML），复制到用户壁纸库并重新扫描
//
//  注意：这是 UI 原型，暂停/音量等状态保存在本进程并持久化；
//  后续接入核心服务（Step 5 多进程 IPC）时，把这里的 mutate 方法换成
//  向核心发消息即可，UI 侧消息协议保持不变。
// ============================================================================

#pragma once

#include "common/json.h"
#include "core/wallpaper_package.h"

#include <cstdint>
#include <filesystem>
#include <map>
#include <set>
#include <string>
#include <vector>

namespace mslwp::ui {

// 应用使用的全部本机路径（启动时解析一次；失败时回退到可执行文件目录）
struct AppPaths
{
    std::filesystem::path exeDir;               // <exe 所在目录>
    std::filesystem::path uiDir;                // <exe>\assets\ui（HTML/CSS/JS 界面）
    std::filesystem::path builtinWallpapers;    // <exe>\assets\default_wallpapers（内置示例包）
    std::filesystem::path appDataDir;           // %APPDATA%\MSLiveWallpaper
    std::filesystem::path userWallpapers;       // 用户导入壁纸库（默认项目根 wallpapers/；设置可改）
                                                 // 非开发布局时回退 %APPDATA%\MSLiveWallpaper\wallpapers
    std::filesystem::path settingsFile;         // %APPDATA%\MSLiveWallpaper\settings.json
    std::filesystem::path localAppDataDir;      // %LOCALAPPDATA%\MSLiveWallpaper
    std::filesystem::path thumbCacheDir;        // %LOCALAPPDATA%\MSLiveWallpaper\thumbnails
    std::filesystem::path webviewDataDir;       // %LOCALAPPDATA%\MSLiveWallpaper\WebView2

    static AppPaths Resolve();
};

// 壁纸库中的一项（已校验的壁纸包 + 排序/展示辅助信息）
struct LibraryItem
{
    lwp::core::WallpaperPackage pkg;
    std::filesystem::path dir;      // 包根目录
    bool userLibrary = false;       // true=来自用户导入库；false=内置或附加库
    std::int64_t addedAtMs = 0;     // 清单最后修改时间（Unix 毫秒），用于按时间排序
};

class Store
{
public:
    Store() = default;
    explicit Store(AppPaths paths);

    const AppPaths& Paths() const { return paths_; }

    // 读取 settings.json（不存在/损坏时使用默认值；不报错）
    void LoadSettings();
    // 写入 settings.json（原子写：临时文件 + MoveFileEx）；dirty 标记用于合并高频修改
    bool SaveSettings();
    bool dirty() const { return dirty_; }
    void MarkDirty() { dirty_ = true; }

    // 重新扫描壁纸库：用户库优先于内置库，其次为 extraRoots；同 id 只保留高优先级
    void ScanLibraries(const std::vector<std::filesystem::path>& extraRoots);
    const std::vector<LibraryItem>& Items() const { return items_; }
    LibraryItem* Find(const std::wstring& id);
    const LibraryItem* Find(const std::wstring& id) const;
    const LibraryItem* Current() const;
    LibraryItem* Current();

    // ---- 当前壁纸控制状态 ----
    const std::string& theme() const { return theme_; }
    void SetTheme(const std::string& theme);       // 仅接受 "dark" / "light"

    const std::wstring& appliedId() const { return appliedId_; }
    bool ApplyWallpaper(const std::wstring& id);   // 不存在返回 false
    // 清除当前应用壁纸（允许“未应用”状态，如删除当前壁纸且无可用替代时）
    void ClearAppliedWallpaper();

    bool paused() const { return paused_; }
    void SetPaused(bool paused);
    int volume() const { return volume_; }
    void SetVolume(int volume);                    // 限制到 0..100
    bool muted() const { return muted_; }
    void SetMuted(bool muted);

    // ---- 属性值 ----
    // 返回该壁纸最终生效的属性值（已保存值经校验；非法/缺失回退默认值）
    lwp::json::Value ValuesFor(const LibraryItem& item) const;
    // 校验并保存单个属性值；未知壁纸/属性或值非法返回 false
    bool SetPropertyValue(const LibraryItem& item, const std::string& key,
                          const lwp::json::Value& value);

    // 导入壁纸包目录：校验 → 复制到用户库 → 重新扫描；成功写入 outId
    bool ImportLibraryDir(const std::vector<std::filesystem::path>& extraRoots,
                          const std::filesystem::path& sourceDir, std::wstring& outId,
                          std::string& error);

    // 导入单个壁纸文件（静态图片 / GIF / 视频 / HTML）：在用户壁纸库生成自包含壁纸包
    // 并重新扫描；成功写入 outId。HTML 按其所在整个文件夹复制（Lively 做法）。
    bool ImportSingleFile(const std::vector<std::filesystem::path>& extraRoots,
                          const std::filesystem::path& sourceFile, std::wstring& outId,
                          std::string& error);

    // 更改壁纸包存储位置：可把现有壁纸迁移到新目录；成功更新 paths_.userWallpapers 并置 dirty。
    bool SetWallpaperDir(const std::filesystem::path& newDir, bool migrateExisting,
                         std::string& error);

    // 重命名壁纸：在 settings.json 中保存标题覆盖（id → 标题），不修改壁纸包 manifest；
    // 对内置与用户壁纸都有效，重启/重扫后保持。标题为空/过长/含控制字符时返回 false。
    bool RenameWallpaper(const std::wstring& id, const std::wstring& newTitle, std::string& error);

    // Web 壁纸/预览 iframe 的动画帧率上限（fps；0=不限，默认 30）
    int fpsLimit() const { return fpsLimit_; }
    // 设置帧率上限（仅接受 0 或 5..240）；非法返回 false
    bool SetFpsLimit(int fps);

    // ---- 收藏（置顶显示）----
    // 收藏状态保存到 settings.json 的 favorites（壁纸 id 数组）；置顶排序由 UI 实现
    bool IsFavorite(const std::wstring& id) const { return favorites_.count(id) != 0; }
    // 设置/取消收藏；壁纸不存在时返回 false
    bool SetFavorite(const std::wstring& id, bool favorite);

    // ---- 删除壁纸（物理删除）----
    // 物理删除壁纸包目录（要求位于壁纸库根目录内），并清理 titles/values/favorites 中的条目；
    // 成功后从 items_ 移除该项（调用方随后重新 ScanLibraries 刷新）；失败写 error。
    bool DeleteWallpaper(const std::wstring& id, std::string& error, std::wstring& outTitle);

    // 设置里保存的属性值原始文档（只用于序列化）
    const lwp::json::Value& savedValues() const { return valuesDoc_; }

private:
    bool ValidateValue(const lwp::core::PropertyDefinition& def, const lwp::json::Value& in,
                       lwp::json::Value& out) const;
    void EnsureAppliedValid();
    void LoadValuesForItem(const LibraryItem& item, lwp::json::Value& out) const;
    std::wstring MakeUniqueWallpaperId(const std::wstring& stem) const;

    AppPaths paths_;
    std::vector<LibraryItem> items_;

    std::string theme_ = "dark";
    std::wstring appliedId_;
    bool paused_ = false;
    int volume_ = 80;
    bool muted_ = false;
    lwp::json::Value valuesDoc_;   // { "<wallpaper id>": { "<key>": value } }
    std::wstring customWallpaperDir_;  // settings.json wallpaperDir（空=默认位置）
    std::map<std::wstring, std::wstring> customTitles_;  // 壁纸标题覆盖（id → 显示名）
    std::set<std::wstring> favorites_;  // 收藏壁纸 id（settings.json favorites；置顶显示）
    std::vector<std::filesystem::path> extraRoots_;  // 最近一次 ScanLibraries 的附加壁纸库（删除时校验路径）
    int fpsLimit_ = 30;                // Web 壁纸动画帧率上限（0=不限）
    bool dirty_ = false;
};

// 小工具：JSON 值转可读字符串（日志/错误信息用）
std::string ValueToDebugString(const lwp::json::Value& value);

// 按扩展名判定单文件壁纸类型（返回 "image" / "gif" / "video" / "web"）；
// 不支持时返回空字符串并把原因写入 error（UTF-8）。
std::wstring DetectSingleWallpaperFileType(const std::filesystem::path& file,
                                           std::string& error);

}  // namespace mslwp::ui
