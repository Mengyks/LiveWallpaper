# LiveWallpaper

Windows 动态壁纸软件，技术路线为 Win32 原生 + Direct3D 11 + DirectComposition + C++20，目标是低占用、不依赖 Steam、完全本地化。

当前进度：

- **阶段 A（收口与加固）已完成**：桌面挂载层与 DComp 渲染宿主模块化、CMake + Ninja 构建、最简日志、启动自检/回滚与系统事件恢复。
- **Phase 1 MVP 已跑通**：同进程 WebView2（composition hosting）加载本地 HTML 页面，循环播放本地 MP4 视频壁纸；WebView2 不可用或缺少视频时自动回退到演示动画。
- **JS 事件协议 v1 已接入**：Web 壁纸页面 `ready` 上报、宿主 `state`（暂停/恢复）下发、JS 执行后回传 `state`、视频 `error` 上报；`Ctrl+Alt+P` 热键可切换暂停/恢复（对 web 与 video 播放器均生效）。
- **Step 1 已完成（壁纸包 + Player 抽象 + mpv 视频播放器）**：`wallpaper.json` 壁纸包加载与校验、`Player` 统一接口与 `PlayerRegistry`（`web` → WebView2、`video` → mpv 子进程）；本地视频文件可经 mpv 硬解循环播放并支持暂停/恢复。完整暂停策略与配置界面尚未实现。
- **Step 2 已完成（InputRouter 鼠标交互转发）**：RawInput（`RIDEV_INPUTSINK`）全局捕获鼠标 → 桌面/图标/暂停过滤 → 显示器局部坐标 → `Player::OnInput` → WebView2 `SendMouseInput`（移动/按下/抬起/滚轮/拖拽/离开）；移动限速 16ms，按下/抬起/滚轮不丢；普通应用窗口与暂停状态不转发；桌面图标默认不转发（`LWP_INPUT_OVER_ICONS=1` 可临时开启）；页面光标变化（`CursorChanged`）尝试跟随。

## 构建

依赖：

- Windows 10/11（24H2+ 使用 raised desktop 挂载路径，更早版本走经典 WorkerW 分支）
- Visual Studio 2022 Build Tools（MSVC 14.44+）与 Windows SDK 10.0.26100
- CMake 3.20+ 与 Ninja（VS 自带即可）
- WebView2 Runtime（Windows 11 自带；开发机 159.0.4402.55）
- WebView2 SDK 1.0.4402.50：由 `scripts/fetch_webview2.ps1` 下载到 `third_party/webview2`（不入库；`build.bat` 检测缺失时自动下载，可用环境变量 `LWP_HTTP_PROXY` 指定代理）
- mpv Windows 构建（`scripts/fetch_mpv.ps1` 从 GitHub `shinchiro/mpv-winbuild-cmake` 下载最新 x86_64 版到 `third_party/mpv`，不入库；`build.bat` 缺失时自动下载，失败只告警不阻塞构建；解压依赖 Windows 11 自带 `tar.exe` 或 7z）。公开构建通常为 GPL 许可，闭源分发前需评估或自建 LGPL 构建。

```bat
cmd /c build.bat
```

产物位于 `build/bin/LiveWallpaper.exe`；`third_party/mpv` 存在时会复制 `mpv.exe` 与 `d3dcompiler_43.dll` 到 `build/bin/mpv/`。如 VS Build Tools 不在默认位置，可设置环境变量 `LWP_VS_DIR` 指向安装根目录（或依赖 `vswhere` 自动探测）。

## 运行

1. 默认壁纸包是 `assets\wallpapers\demo-video`（`wallpaper.json` + `index.html`，`type: web`）：把一个本地视频放到 `assets/wallpapers/demo-video/video.mp4`（建议 H.264 MP4、1080p/4K、可循环；视频文件不入库；构建时会随 `assets/` 复制到 `build/bin/assets/`）。
2. 运行 `build/bin/LiveWallpaper.exe`，**不要以管理员身份运行**。
3. 缺少 `video.mp4`、`wallpaper.json` 校验失败、mpv 不可用或 WebView2 不可用时，程序回退到清屏色演示动画并在日志写明原因。

### 壁纸包与自定义壁纸

用命令行 `--wallpaper <path>` 或环境变量 `LWP_WALLPAPER`（命令行优先）指定其他壁纸：

```bat
build\bin\LiveWallpaper.exe --wallpaper D:\path\to\wallpaper_package_dir
build\bin\LiveWallpaper.exe --wallpaper D:\path\to\wallpaper.json
build\bin\LiveWallpaper.exe --wallpaper D:\path\to\page.html
build\bin\LiveWallpaper.exe --wallpaper D:\path\to\video.mp4
```

| path 形式 | 行为 |
|---|---|
| 含 `wallpaper.json` 的目录 | 按 manifest 加载，`type` 决定播放器（`web` / `video`） |
| `wallpaper.json` 文件 | 同上（包根目录为其所在目录） |
| 单个 HTML 文件（`.html`/`.htm`） | 兼容旧用法：推断为 `type: web` 临时包 |
| 单个视频文件（`.mp4`/`.webm`/`.mkv`/`.mov`/`.m4v`/`.avi`） | 推断为 `type: video` 临时包（走 mpv） |
| 含 `index.html` 的目录（无 manifest） | 兼容旧用法：推断为 `type: web` 临时包 |

#### 壁纸包 `wallpaper.json`（version 1）

| 字段 | 说明 |
|---|---|
| `version` | 必填，包格式版本（当前仅支持 `1`） |
| `id` / `title` | 必填唯一标识 / 可选展示名（缺省用 `id`） |
| `type` | 必填，播放器类型：`web`（WebView2）/ `video`（mpv） |
| `entry` | 必填，入口文件（包内相对路径；不能是绝对路径或包含 `..`） |
| `thumbnail` | 可选预览图（包内相对路径，壁纸库用） |
| `requiredFiles` | 可选，入口之外的必需文件数组（缺失则校验失败、回退演示动画） |
| `permissions` | 可选权限数组：`pointer` / `keyboard` / `microphone` / `network` / `system-audio`，默认全部拒绝（当前仅解析/校验，能力在后续步骤生效） |
| `properties` | 可选对象，用户可调属性定义（Step 3 使用；当前只校验类型） |
| `arguments` | 可选播放参数，`type: video` 生效：`loop`（默认 `true`）、`muted`（默认 `true`）、`hwdec`（默认 `"auto-safe"`）、`mpvArgs`（追加给 mpv 的参数数组） |

`type: web` 示例（即默认 demo-video 包）：

```json
{
  "version": 1,
  "id": "demo-video",
  "title": "演示视频壁纸",
  "type": "web",
  "entry": "index.html",
  "requiredFiles": ["video.mp4"],
  "permissions": [],
  "arguments": {}
}
```

`type: video` 示例（mpv 子进程播放）：

```json
{
  "version": 1,
  "id": "my-video",
  "title": "我的视频壁纸",
  "type": "video",
  "entry": "video.mp4",
  "arguments": { "loop": true, "muted": true, "hwdec": "auto-safe" }
}
```

说明：

- Web 壁纸：WebView2 通过虚拟主机 `https://wallpaper.local/` 映射包根目录；任意自包含 HTML/CSS/JS/Canvas 页面均可渲染。鼠标交互已支持（Step 2，见下文“鼠标交互”）；键盘输入尚未转发（Step 4）。
- 视频壁纸：mpv 子进程以 `--wid=<宿主窗口>` 嵌入宿主窗口，`vo=gpu`（`gpu-context=d3d11`）+ `--hwdec` 硬解、`--panscan=1.0` 等比铺满裁切、`--loop-file=inf`、默认静音；暂停/恢复经命名管道 JSON IPC 下发。`mpv.exe` 查找顺序：环境变量 `LWP_MPV`（可指 exe 或目录）→ `<exe目录>\mpv\mpv.exe` → `<exe目录>\mpv.exe` → `<程序目录>\..\..\third_party\mpv\mpv.exe`。
- 页面如需使用宿主事件协议（`ready/state/error`），需自行接入 `window.chrome.webview`（参考 `assets/wallpapers/demo-video/index.html`）；不接入也不影响页面渲染。mpv 视频壁纸由宿主直接通过 IPC 暂停/恢复。
- 性能基线（1080p H.264 视频、2560×1600@200%、3 秒采样，详见 [HANDOFF.md](HANDOFF.md)）：mpv 总内存约 404MB / CPU 7.3% 单核 / GPU 16.0%；WebView2 `<video>` 约 721MB / 16.4% 单核 / 30.0%。

### 鼠标交互（Step 2）

`web` 壁纸页面现在可以像普通网页一样响应鼠标移动、悬停、点击、滚轮、拖拽（例如 `test_resource/black-hole.html` 的光斑、控制面板开关与滑块）：

- **捕获**：`src/host/input_router.cpp` 在隐藏控制窗口上注册 RawInput 鼠标（`RIDEV_INPUTSINK`），被动监听全局鼠标，不拦截也不消耗系统输入。
- **过滤**：仅当当前播放器可交互（`web`）、未暂停、光标位于桌面区域（`WindowFromPoint` 顶层根窗口为 `Progman`/`WorkerW`）且不在桌面图标上时才转发；普通应用窗口、任务栏、桌面右键菜单等不转发。`Ctrl+Alt+P` 暂停后立即停止转发并发送 LEAVE；恢复后继续。
- **桌面图标策略**：默认**不转发**图标区域（用桌面图标 `SysListView32` 的跨进程 `LVM_HITTEST` 判断），点击图标仍由 Shell 正常选中/双击；设置环境变量 `LWP_INPUT_OVER_ICONS=1` 可在图标上同时转发给壁纸（此时桌面图标也会同时收到真实鼠标事件，后续设置界面会接管该开关）。
- **坐标与注入**：屏幕物理像素 → 显示器局部物理像素（支持副屏负坐标；多屏按每显示器一个宿主窗口/播放器条目的 per-monitor 布局设计），由 `WebPlayer::OnInput` 调用 `SendMouseInput`（MOVE / LEFT/RIGHT/MIDDLE DOWN/UP / WHEEL / LEAVE）；`CursorChanged` 事件中尽力 `SetCursor` 跟随页面光标。
- **限速**：鼠标移动最多每 16ms 转发一次（合并为最新位置）；按下/抬起/滚轮立即转发不丢失，发送前强制冲刷当前位置。日志默认只在“开始/停止向显示器转发”时各记一条，不刷屏。
- **调试**：`LWP_INPUT_LOG=1` 会记录每个转发事件（便于排查坐标/事件问题）。
- **限制**：跨屏 span/duplicate 布局未实现，多屏本机未实测；键盘与输入法在 Step 4 接入；`pointer` 权限暂未用 manifest 门控（Step 4 统一权限模型）；mpv 视频壁纸不接收鼠标输入。

| 热键 | 作用 |
|---|---|
| `Ctrl+Alt+Q` | 退出程序（销毁宿主窗口与 mpv 子进程，桌面恢复原样） |
| `Ctrl+Alt+R` | 强制重新挂载（验证恢复逻辑） |
| `Ctrl+Alt+P` | 暂停/恢复当前壁纸（Web 壁纸经 JS 事件协议下发 `state`；视频壁纸经 mpv IPC） |

### JS 事件协议 v1（最小可用，Web 壁纸）

消息均为 JSON 对象，带 `version: 1`；WebView2 的 JS 桥为 `window.chrome.webview`。

| 方向 | 消息 | 含义 |
|---|---|---|
| 宿主 → JS | `{"version":1,"type":"state","paused":true\|false}` | 暂停/恢复视频 |
| JS → 宿主 | `{"version":1,"type":"ready","video":{...}}` | 页面与视频元数据就绪 |
| JS → 宿主 | `{"version":1,"type":"state","paused":true\|false}` | 执行指令后的真实状态 |
| JS → 宿主 | `{"version":1,"type":"error","message":"..."}` | 视频/播放错误 |

宿主在收到 `ready` 后会自动同步当前暂停状态，因此重挂/Explorer 重启后暂停状态不会丢失。协议解析目前是简化实现，扩展事件类型前会替换为正式 JSON 库（壁纸包解析与 mpv IPC 已使用 `src/common/json`）。

日志位于 `%LOCALAPPDATA%\LiveWallpaper\logs\app.log`（超过 1 MiB 轮转为 `app.old.log`）；壁纸包加载结果、mpv 启动命令、IPC 事件、播放器切换（隐藏/恢复演示动画）都会记录。

## 代码结构

```
src\
  common\     日志（log）、最小 JSON 解析（json）、编码转换（text）
  core\       主服务（app）、壁纸包（wallpaper_package：wallpaper.json 解析/校验）
  host\       桌面挂载层（desktop_layer）+ DComp 渲染宿主（render_host）+ 鼠标输入路由（input_router）
  players\    player（Player 抽象接口）、player_registry（按壁纸包 type 创建）
    web\      web_player（WebView2 composition hosting）
    video\    video_player（mpv 子进程 + JSON IPC）
  ui\         设置界面，后续阶段填充
assets\       壁纸资源（demo-video 的 wallpaper.json + HTML 页面；本地视频不入库）
scripts\      开发辅助脚本（下载 WebView2 SDK / mpv）
```

详细架构、踩坑记录、验证记录与路线图见 [HANDOFF.md](HANDOFF.md)；Phase 1 后续落地顺序（壁纸包/Player 接口/输入/音频/协议/多进程）见 [docs/PHASE1_PLAN.md](docs/PHASE1_PLAN.md)。
