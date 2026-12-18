// ============================================================================
//  core/wallpaper_package —— 壁纸包（目录 + wallpaper.json）加载与校验
//
//  壁纸包是最小分发单位：一个目录，里面放入口文件（index.html / video.mp4 等）
//  和清单 wallpaper.json。清单格式（version 1）：
//
//    {
//      "version": 1,                  // 必填，包格式版本（当前仅支持 1）
//      "id": "demo-video",            // 必填，唯一标识
//      "title": "演示视频壁纸",        // 可选，展示名（缺省用 id）
//      "type": "web",                 // 必填，播放器类型：web / video / image / gif（后续 scene）
//      "entry": "index.html",         // 必填，入口文件（包内相对路径）
//      "thumbnail": "thumb.png",      // 可选，预览图（壁纸库用）
//      "requiredFiles": ["video.mp4"],// 可选，入口之外的必需文件（缺失则校验失败）
//      "permissions": ["pointer"],    // 可选，授予页面的能力（默认全部拒绝）
//                                     //   支持：pointer / keyboard / microphone /
//                                     //         network / system-audio
//      "properties": {                // 可选，用户可调属性定义（Step 3 生效，值由 PropertyStore 持久化）
//        "speed": { "type": "slider", "label": "速度", "min": 0.2, "max": 3, "step": 0.05, "default": 1 },
//        "color": { "type": "color", "label": "颜色", "default": "#ffaa00" },
//        "mode":  { "type": "dropdown", "label": "模式",
//                   "options": [{"label":"慢","value":"slow"},{"label":"快","value":"fast"}],
//                   "default": "slow" },
//        "flag":  { "type": "checkbox", "label": "开关", "default": true },
//        "note":  { "type": "text", "label": "文字", "default": "" },
//        "file":  { "type": "file", "label": "文件", "default": "" }
//      },
//      "arguments": {                 // 可选，播放参数（type=video 时生效）
//        "loop": true,                //   是否循环（默认 true）
//        "muted": true,               //   是否静音（默认 true）
//        "hwdec": "auto-safe",        //   硬件解码模式（默认 auto-safe）
//        "mpvArgs": ["--cache=no"]    //   追加给 mpv 的额外参数（可选）
//      }
//    }
//  properties 支持的类型：slider（数值，带 min/max/step）/ color（#RRGGBB）/
//  dropdown（options + default）/ checkbox（bool）/ text（字符串）/ file（字符串路径）。
//
//  兼容旧的 --wallpaper / LWP_WALLPAPER 用法（没有 wallpaper.json 时自动推断为临时包）：
//    - 单个 HTML 文件         → type=web，root=文件所在目录，entry=文件名
//    - 单个视频文件(.mp4 等)  → type=video，root=文件所在目录，entry=文件名
//    - 单个静态图片(.jpg 等)  → type=image，root=文件所在目录，entry=文件名
//    - 单个动图(.gif)         → type=gif，root=文件所在目录，entry=文件名
//    - 目录（无 wallpaper.json 但有 index.html）→ type=web，entry=index.html
//
//  路径安全：entry / thumbnail / requiredFiles 必须是包内相对路径，
//  拒绝绝对路径、盘符与 ".."，防止壁纸包逃逸出自身目录。
// ============================================================================

#pragma once

#include "common/json.h"

#include <filesystem>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace lwp::core {

// 用户可调属性定义（wallpaper.json 的 properties 字段；值由 PropertyStore 管理与持久化）
struct PropertyDefinition
{
    std::string key;             // 属性键（包内唯一；在 JSON 里作为 properties 对象的字段名）
    std::string type;            // slider / color / dropdown / checkbox / text / file
    std::string label;           // 展示名（缺省用 key）
    json::Value defaultValue;    // 默认值（类型由 type 决定）
    double min = 0.0;            // slider：最小值
    double max = 1.0;            // slider：最大值
    double step = 0.0;           // slider：步进（0=连续）
    std::vector<std::pair<std::string, std::string>> options;  // dropdown：(value, label)
};

// type=video 的播放参数（来自 wallpaper.json 的 arguments 字段）
struct VideoArguments
{
    bool loop = true;                        // 循环播放（--loop-file=inf）
    bool muted = true;                       // 壁纸默认静音（--mute=yes）
    std::wstring hwdec = L"auto-safe";       // 硬件解码（--hwdec=auto-safe）
    std::vector<std::wstring> extraArgs;     // 追加给 mpv 的额外参数（高级设置）
};

// 已校验的壁纸包
struct WallpaperPackage
{
    std::filesystem::path root;              // 包根目录（绝对路径）
    std::wstring id;                         // 唯一标识
    std::wstring title;                      // 展示名
    std::wstring type;                       // 播放器类型："web" / "video"
    std::wstring entry;                      // 入口文件（相对 root，正斜杠分隔）
    std::wstring thumbnail;                  // 可选预览图（相对 root）
    std::vector<std::wstring> requiredFiles; // 入口之外必须存在的文件（相对 root）
    std::vector<std::wstring> permissions;   // 授予页面的权限（空 = 全部拒绝）
    std::vector<PropertyDefinition> properties;  // 用户可调属性定义（可为空）
    VideoArguments video;                    // type=video 播放参数
    bool fromManifest = false;               // true=来自 wallpaper.json；false=旧用法推断的临时包

    // 把包内相对路径解析成基于 root 的本地路径（已转换为本机首选分隔符）
    std::filesystem::path Resolve(const std::wstring& relative) const;
    // 入口文件的完整路径
    std::filesystem::path EntryPath() const { return Resolve(entry); }
    // 是否拥有某项权限（区分大小写，与 manifest 中声明一致）
    bool HasPermission(std::wstring_view permission) const;
};

// 加载并校验壁纸包。
//   input：目录（含 wallpaper.json）、wallpaper.json 文件，或兼容旧用法的
//          单个 HTML/视频文件、含 index.html 的目录。
// 成功返回 true 并写入 out；失败返回 false，error 为 UTF-8 中文原因。
bool LoadWallpaperPackage(const std::filesystem::path& input, WallpaperPackage& out,
                          std::string& error);

// 默认壁纸包目录：<exe 所在目录>\assets\default_wallpapers\demo-video
// 获取失败（极少见）返回空路径。
std::filesystem::path DefaultWallpaperPackageDir();

// 读取壁纸覆盖路径：命令行 --wallpaper <path> / --wallpaper=<path> 优先，
// 其次是环境变量 LWP_WALLPAPER。返回空表示未指定（使用默认壁纸包）。
std::filesystem::path GetWallpaperOverridePath();

}  // namespace lwp::core
