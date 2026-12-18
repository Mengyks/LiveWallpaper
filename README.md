# LiveWallpaper

Windows 动态壁纸软件，技术路线为 Win32 原生 + Direct3D 11 + DirectComposition + C++20，目标是低占用、不依赖 Steam、完全本地化。

当前进度：

- **阶段 A（收口与加固）已完成**：桌面挂载层与 DComp 渲染宿主模块化、CMake + Ninja 构建、最简日志、启动自检/回滚与系统事件恢复。
- **Phase 1 MVP 已跑通**：同进程 WebView2（composition hosting）加载本地 HTML 页面，循环播放本地 MP4 视频壁纸；WebView2 不可用或缺少视频时自动回退到演示动画。
- **JS 事件协议 v1 已接入**：Web 壁纸页面 `ready` 上报、宿主 `state`（暂停/恢复）下发、JS 执行后回传 `state`、视频 `error` 上报；`Ctrl+Alt+P` 热键可切换暂停/恢复（对 web 与 video 播放器均生效）。
- **Step 1 已完成（壁纸包 + Player 抽象 + mpv 视频播放器）**：`wallpaper.json` 壁纸包加载与校验、`Player` 统一接口与 `PlayerRegistry`（`web` → WebView2、`video` → mpv 子进程）；本地视频文件可经 mpv 硬解循环播放并支持暂停/恢复。完整暂停策略与配置界面尚未实现。
- **Step 2 已完成（InputRouter 鼠标交互转发）**：RawInput（`RIDEV_INPUTSINK`）全局捕获鼠标 → 桌面/图标/暂停过滤 → 显示器局部坐标 → `Player::OnInput` → WebView2 `SendMouseInput`（移动/按下/抬起/滚轮/拖拽/离开）；移动限速 16ms，按下/抬起/滚轮不丢；普通应用窗口与暂停状态不转发；桌面图标默认不转发（`LWP_INPUT_OVER_ICONS=1` 可临时开启）；页面光标变化（`CursorChanged`）尝试跟随。
- **Step 3 已完成（AudioBus / SystemBus / PropertyStore / 协议 v2 / 自动暂停）**：WASAPI loopback 128 段频谱（约 30Hz，`system-audio` 权限控制）；时间/电源/显示/全屏/锁屏/远程桌面系统状态；暂停原因聚合（用户热键/全屏应用/电池/锁屏/远程桌面，任一原因即暂停）；壁纸属性定义解析、持久化到 `%APPDATA%\LiveWallpaper\settings.json` 并支持手改热更新；JS 事件协议 v2（`state.reasons`/`properties`/`audio`/`system`，完整 JSON 解析，非法/未知消息只告警不崩溃）。
- **Step 4 已完成（权限模型与安全策略：指针/键盘/麦克风/网络）**：manifest `permissions` 全部生效、默认拒绝（启动日志记录授权来源，不记录按键内容/音频内容）；`pointer` 门控鼠标转发；`keyboard` 仅在桌面激活时被动捕获并过滤系统键/IME，经协议 v2 `key` + 自动注入的 DOM 适配脚本合成 `KeyboardEvent`；`microphone` 经 WebView2 `PermissionRequested` 仅虚拟主机来源+权限允许，其余拒绝；`network` 控制外部网络资源（未授权 403）；所有页面禁用上下文菜单/DevTools/脚本对话框/状态栏/缩放，外链导航/弹窗/下载一律拒绝。
- **MSLiveWallpaper 桌面应用（UI + 核心整合，2026-12-17）**：`MSLiveWallpaper.exe` 作为唯一入口，启动后自动拉起核心 `LiveWallpaper.exe --managed` 并通过 stdin/stdout JSON 行 IPC 控制真实桌面壁纸——「应用 / 暂停 / 音量 / 静音 / 属性设置」实时生效到桌面；核心崩溃自动重启；关闭界面隐藏到托盘（壁纸继续播放），托盘退出同时停止核心与 mpv。新增开机自启动（HKCU Run + `--autostart` 隐藏启动）；右侧「预览壁纸」与放大的底部「当前壁纸」改为实时动图 iframe（悬停显示播放/暂停按钮，预览暂停与真实壁纸暂停完全隔离，属性修改实时同步到预览动图与桌面壁纸）；11 个示例壁纸包升级为协议 v2 属性/暂停响应（详见 [docs/UI_PROTOTYPE.md](docs/UI_PROTOTYPE.md)）。
- **播放器子进程隔离（2026-12-17）**：核心 `LiveWallpaper.exe --managed` 只负责桌面挂载/演示动画兜底/输入/音频/系统/暂停/属性/UI IPC；真正的播放器（WebView2 / mpv / IDesktopWallpaper）运行在独立 `LiveWallpaper.exe --player-host` 子进程中，由核心 `RemotePlayer` 代理通过 stdin/stdout JSON 行 IPC 驱动。子进程在宿主窗口内创建自己的渲染子窗口（web 类型使用子进程本地 D3D11/DComp + WebView2 composition hosting；mpv 嵌入该子窗口）。子进程崩溃/退出会自动检测、清理残留进程树（mpv/WebView2）、按退避自动重启并重发完整状态，连续异常则回退演示动画（详见 [docs/UI_PROTOTYPE.md](docs/UI_PROTOTYPE.md) 6.4）。
- **预览加载修复（2026-12-17）**：解决实时预览 iframe 每次切换固定约 2 秒加载、以及 UI 隐藏 10 秒释放 WebView2 后预览加载失败的问题——WebView2 关闭 SmartScreen 导航节流（`--disable-features=msSmartScreenProtection`，本地虚拟主机内容无需在线信誉检查），预览虚拟主机映射改为记录「主机→包目录」并在 UI WebView2 重建/目录变化时重新注册；修复后预览 iframe 加载 ~18–72ms（详见 [docs/UI_PROTOTYPE.md](docs/UI_PROTOTYPE.md) 6.4）。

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

产物位于 `build/bin/LiveWallpaper.exe`（核心壁纸服务）与 `build/bin/MSLiveWallpaper.exe`（桌面应用入口：UI + 自动管理核心），首次使用直接运行 `build/bin/MSLiveWallpaper.exe` 即可；`third_party/mpv` 存在时会复制 `mpv.exe` 与 `d3dcompiler_43.dll` 到 `build/bin/mpv/`；`assets/`（含 `assets/ui` 界面资源与示例壁纸包）会复制到 `build/bin/assets/`（内容未变的文件不重写，保留修改时间以复用缩略图缓存）。如 VS Build Tools 不在默认位置，可设置环境变量 `LWP_VS_DIR` 指向安装根目录（或依赖 `vswhere` 自动探测）。

## 运行

1. 默认壁纸包是 `assets\default_wallpapers\demo-video`（`wallpaper.json` + `index.html`，`type: web`）：把一个本地视频放到 `assets/default_wallpapers/demo-video/video.mp4`（建议 H.264 MP4、1080p/4K、可循环；视频文件不入库；构建时会随 `assets/` 复制到 `build/bin/assets/`）。
2. 运行 `build/bin/LiveWallpaper.exe`，**不要以管理员身份运行**。
3. 缺少 `video.mp4`、`wallpaper.json` 校验失败、mpv 不可用或 WebView2 不可用时，程序回退到清屏色演示动画并在日志写明原因。

### MSLiveWallpaper 桌面应用

```bat
build\bin\MSLiveWallpaper.exe                 :: 正常启动：主界面 + 自动启动核心桌面壁纸
build\bin\MSLiveWallpaper.exe --autostart     :: 开机自启动模式：隐藏到托盘，直接恢复桌面壁纸
build\bin\MSLiveWallpaper.exe --library test_resource   :: 可选：附加壁纸库目录（可重复）
```

- **合并启动**：`MSLiveWallpaper.exe` 自动启动同目录的 `LiveWallpaper.exe --managed`（隐藏窗口），通过标准输入/输出 JSON 行 IPC 下发 `applyWallpaper / setProperty / setPaused / setVolume / setMuted / shutdown` 并接收 `status / error`；核心退出时 UI 自动重启并恢复当前壁纸与状态。
- **真实控制**：界面/托盘里的应用壁纸、暂停/继续、音量、静音、属性修改都会作用到桌面壁纸（Web 页面经协议 v2 `properties/state/volume`，mpv 经 IPC `volume/mute/pause`）；核心原有全屏/电池/锁屏/远程桌面自动暂停继续生效。
- **托盘与退出**：关闭主窗口只隐藏到托盘（桌面壁纸继续播放）；托盘右键菜单：打开/隐藏主界面、暂停/继续、静音、音量（六档）、切换壁纸、设置、退出；退出时先停止核心与 mpv 再退出；全局热键 `Ctrl+Alt+P` 暂停/继续、`Ctrl+Alt+M` 静音（受管模式核心不再注册热键）。
- **主界面**：蓝灰暗色 + 冰蓝强调色极简布局（深色/亮色主题）：顶部细工具栏只保留品牌小图标 + 名称，右上角统一为「导入」「设置」两个幽灵图标+文字按钮（版本号移至底栏右下极小低对比文字）；左侧轻量文字过滤列表（全部/图片/视频/Web/交互型/音频响应，选中项左侧 2px 强调竖线，无复选框与统计）；中间无边框搜索胶囊 + 轻量排序文字「排序：添加时间 ↓」+ 3 列圆角缩略图网格（14px 间距，无外层大框，悬停才出现淡边框/名称浮层，悬停与选中微微放大）+ 右下轻量分页（第 X / Y 页 · 共 N 项 + 页码按钮，当前页强调胶囊）；右侧预览栏以淡竖线分隔（空态为圆角虚线块 + 图标 +「选择壁纸以预览」，选中后显示实时预览、属性设置、唯一主按钮「应用」与幽灵「取消」）；底部 104px 当前壁纸实时预览栏（144px 16:9 动态预览 + 标题/播放状态/音量 + 圆形图标暂停/静音 + 细音量滑杆 + 右对齐低对比快捷键与版本号）。
- **收藏 / 物理删除 / 拖放导入（2026-12-18）**：
  - 收藏：卡片左上角悬停/聚焦显示蓝紫粉渐变四角星，点击收藏后星标常显并置顶显示（`settings.json` 的 `favorites` 持久化，重启/重扫保持），再次点击取消收藏。
  - 删除：卡片右上角悬停/聚焦显示红色叉，点击弹出确认对话框；确认后物理删除壁纸包目录（并清理设置里的标题/属性/收藏条目）。删除当前应用壁纸时优先自动切换到其他壁纸（无可用壁纸则回退演示动画），等核心停止旧播放器后再删除文件。
  - 拖放导入：将图片 / 动图 / 视频 / HTML 文件拖到中间壁纸区（显示“松开以导入壁纸”遮罩）即可导入，复用「导入」按钮的完整导入流程（WebView2 `postMessageWithAdditionalObjects` 获取真实文件路径；单文件导入后自动应用）。
- **应用图标**：`assets/ui/app.ico` 由 `assets/ico` 的源图生成（多尺寸 ICO，白底黑标）并嵌入 `MSLiveWallpaper.exe`/`LiveWallpaper.exe` 资源、同时用于窗口/托盘；UI 顶栏品牌图标按深色/亮色主题切换反色图标（`logo-dark.png` / `logo-light.png`）。
- **导入增强（单文件 + 壁纸包文件夹）**：
  - 顶部「导入」选择单个或多个壁纸文件（图片 `.jpg/.jpeg/.png/.bmp/.tif/.tiff`、动图 `.gif`、视频 `.mp4/.webm/.mkv/.mov/.m4v/.avi`、网页 `.html/.htm`），自动在用户壁纸库生成自包含壁纸包目录（`wallpaper.json` + 文件副本）；单文件导入成功后直接应用为当前壁纸；
  - **静态图片**走新增的 `image` 类型 `PicturePlayer`（Windows `IDesktopWallpaper` 设为系统壁纸，零常驻开销，Fill 等比铺满裁切）；**GIF** 走 `gif` 类型复用 mpv 循环播放；**视频** 走现有 mpv；**HTML** 按 Lively 做法：确认后把它所在的整个文件夹整体复制进壁纸库（保留相对路径 CSS/JS/图片，默认无权限）；
  - HTML 所在目录若已有 `wallpaper.json` 则按壁纸包目录导入；重名自动生成 `-2`/`-3` 后缀；原有「导入壁纸包文件夹」保留在设置弹窗。
- **实时预览**：右侧预览与底部当前壁纸预览按类型显示——Web 为页面 iframe、video 为 `video-preview.html` iframe（以上支持悬停暂停，**与真实壁纸暂停隔离**）、image/gif 直接 `<img>` 显示（GIF 原生播放动图）；属性修改实时同步到预览动图（以及真实桌面壁纸）；卡片网格仍用静态低内存缩略图；主窗口隐藏/最小化时自动暂停预览 iframe。
- **内存优化**：主界面隐藏到托盘/最小化时立即挂起 UI WebView2（`TrySuspend` + 内存目标 Low），隐藏超过 10 秒自动释放整套 UI WebView2 环境（含缩略图服务环境引用，使浏览器/渲染/GPU 进程退出）；再次打开时惰性重建并恢复状态（约 2–3 秒）。`--autostart` 隐藏启动时完全不创建 UI WebView2，首次打开主界面才创建。核心 `WebPlayer` 暂停时把内存目标降为 Low；锁屏暂停（`locked`）时隐藏页面并 `TrySuspend` 挂起，解锁恢复并重发状态；全屏/用户/电池暂停不隐藏页面，避免露出下层桌面。
- **壁纸重命名**：选中壁纸后在右侧「属性」区域顶部修改「壁纸名称」并点击「重命名」（或卡片右键「重命名壁纸」）；标题作为 UI 覆盖保存到 `settings.json` 的 `titles`（不修改壁纸包 `wallpaper.json`），对内置与用户壁纸都有效，重启/重扫保持。
- **帧率上限**：设置弹窗「壁纸帧率上限」可选 15 / 24 / 30 / 60 / 不限（默认 30，0=不限）；写入 `settings.json` 的 `fpsLimit`，经核心 IPC `setFpsLimit` 与协议 v2 `state.fpsLimit` 动态下发到 Web 壁纸动画与预览 iframe（注入脚本重写 rAF 节流门限；165Hz 屏上 30 实际约 27.5fps、60 约 55fps 为 vsync 取整；视频/GIF 保持自身帧率）。
- **壁纸包存储位置**：默认内置示例库在 `<exe>\assets\default_wallpapers`，用户导入库在开发布局下为项目根 `wallpapers/`（已加入 `.gitignore`，不入库；非开发布局回退 `%APPDATA%\MSLiveWallpaper\wallpapers`）；设置弹窗「壁纸库」可「更改存储位置…」（可选迁移现有壁纸，写入 `settings.json` 的 `wallpaperDir`）。
- **开机自启动**：设置弹窗开关写入/删除 `HKCU\Software\Microsoft\Windows\CurrentVersion\Run\MSLiveWallpaper`（`"<exe>" --autostart`），并处理 StartupApproved 禁用标记；`--autostart` 启动时不显示主窗口，直接托盘常驻并恢复桌面壁纸。
- **缩略图**：包内 `thumbnail` 优先（SVG 直接使用；光栅图 WIC 缩放为 480px 宽 JPEG 缓存；单文件导入的图片/GIF 直接把 `thumbnail` 指向自身）；缺失时隐藏 WebView2 抓取首帧生成缓存。
- **数据路径**：`assets/default_wallpapers`（内置示例）+ 项目根 `wallpapers/`（导入默认，可设置更改；非开发布局 `%APPDATA%\MSLiveWallpaper\wallpapers`）；设置 `%APPDATA%\MSLiveWallpaper\settings.json`；缩略图缓存 `%LOCALAPPDATA%\MSLiveWallpaper\thumbnails`；UI 日志 `%LOCALAPPDATA%\MSLiveWallpaper\logs\app.log`；核心日志 `%LOCALAPPDATA%\LiveWallpaper\logs\app.log`。
- 详细架构、IPC 协议、验证记录与限制见 [docs/UI_PROTOTYPE.md](docs/UI_PROTOTYPE.md)。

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
| 含 `wallpaper.json` 的目录 | 按 manifest 加载，`type` 决定播放器（`web` / `video` / `image` / `gif`） |
| `wallpaper.json` 文件 | 同上（包根目录为其所在目录） |
| 单个 HTML 文件（`.html`/`.htm`） | 兼容旧用法：推断为 `type: web` 临时包 |
| 单个视频文件（`.mp4`/`.webm`/`.mkv`/`.mov`/`.m4v`/`.avi`） | 推断为 `type: video` 临时包（走 mpv） |
| 单个静态图片（`.jpg`/`.jpeg`/`.png`/`.bmp`/`.tif`/`.tiff`） | 推断为 `type: image` 临时包（`IDesktopWallpaper` 系统壁纸） |
| 单个动图（`.gif`） | 推断为 `type: gif` 临时包（复用 mpv 循环播放） |
| 含 `index.html` 的目录（无 manifest） | 兼容旧用法：推断为 `type: web` 临时包 |

#### 壁纸包 `wallpaper.json`（version 1）

| 字段 | 说明 |
|---|---|
| `version` | 必填，包格式版本（当前仅支持 `1`） |
| `id` / `title` | 必填唯一标识 / 可选展示名（缺省用 `id`） |
| `type` | 必填，播放器类型：`web`（WebView2）/ `video`（mpv）/ `gif`（mpv 循环）/ `image`（`IDesktopWallpaper` 系统壁纸） |
| `entry` | 必填，入口文件（包内相对路径；不能是绝对路径或包含 `..`） |
| `thumbnail` | 可选预览图（包内相对路径，壁纸库用） |
| `requiredFiles` | 可选，入口之外的必需文件数组（缺失则校验失败、回退演示动画） |
| `permissions` | 可选权限数组：`pointer` / `keyboard` / `microphone` / `network` / `system-audio`，默认全部拒绝；Step 4 起全部生效（见“权限模型与安全策略”） |
| `properties` | 可选对象，用户可调属性定义：`slider`（`min`/`max`/`step`/`default`）、`color`（`#RRGGBB`）、`dropdown`（`options`/`default`）、`checkbox`、`text`、`file`（可选 `label`）；当前值持久化到 `%APPDATA%\LiveWallpaper\settings.json` |
| `arguments` | 可选播放参数，`type: video/gif` 生效：`loop`（默认 `true`）、`muted`（默认 `true`）、`hwdec`（默认 `"auto-safe"`）、`mpvArgs`（追加给 mpv 的参数数组） |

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

- Web 壁纸：WebView2 通过虚拟主机 `https://wallpaper.local/` 映射包根目录；任意自包含 HTML/CSS/JS/Canvas 页面均可渲染。鼠标交互（Step 2）与键盘/麦克风（Step 4）均已支持，但需在壁纸包 `wallpaper.json` 的 `permissions` 中声明对应权限（默认拒绝；单文件 `--wallpaper x.html` 没有 manifest，因此默认不接收指针/键盘输入，需要交互请使用带 `permissions` 的壁纸包目录）。
- 视频壁纸：mpv 子进程以 `--wid=<宿主窗口>` 嵌入宿主窗口，`vo=gpu`（`gpu-context=d3d11`）+ `--hwdec` 硬解、`--panscan=1.0` 等比铺满裁切、`--loop-file=inf`、默认静音；暂停/恢复经命名管道 JSON IPC 下发。`mpv.exe` 查找顺序：环境变量 `LWP_MPV`（可指 exe 或目录）→ `<exe目录>\mpv\mpv.exe` → `<exe目录>\mpv.exe` → `<程序目录>\..\..\third_party\mpv\mpv.exe`。
- 静态图片壁纸（`type: image`）：通过 Windows `IDesktopWallpaper` 设为系统壁纸（`Fill` 等比铺满裁切，`SetWallpaper(NULL, path)`），不常驻渲染进程；退出程序后图片保持为 Windows 桌面壁纸（与 Lively 一致）。GIF（`type: gif`）复用 mpv 子进程循环播放。
- 页面如需使用宿主事件协议（`ready/state/error`），需自行接入 `window.chrome.webview`（参考 `assets/default_wallpapers/demo-video/index.html`）；不接入也不影响页面渲染。mpv 视频壁纸由宿主直接通过 IPC 暂停/恢复。
- 性能基线（1080p H.264 视频、2560×1600@200%、3 秒采样，详见 [HANDOFF.md](HANDOFF.md)）：mpv 总内存约 404MB / CPU 7.3% 单核 / GPU 16.0%；WebView2 `<video>` 约 721MB / 16.4% 单核 / 30.0%。

### 鼠标交互（Step 2）

`web` 壁纸页面现在可以像普通网页一样响应鼠标移动、悬停、点击、滚轮、拖拽（例如 `test_resource/black-hole.html` 的光斑、控制面板开关与滑块）：

- **捕获**：`src/host/input_router.cpp` 在隐藏控制窗口上注册 RawInput 鼠标（`RIDEV_INPUTSINK`），被动监听全局鼠标，不拦截也不消耗系统输入。
- **过滤**：仅当当前播放器可交互（`web`）且壁纸包授予 `pointer` 权限、未暂停、光标位于桌面区域（`WindowFromPoint` 顶层根窗口为 `Progman`/`WorkerW`）且不在桌面图标上时才转发；普通应用窗口、任务栏、桌面右键菜单等不转发。`Ctrl+Alt+P` 暂停后立即停止转发并发送 LEAVE；恢复后继续。
- **桌面图标策略**：默认**不转发**图标区域（用桌面图标 `SysListView32` 的跨进程 `LVM_HITTEST` 判断），点击图标仍由 Shell 正常选中/双击；设置环境变量 `LWP_INPUT_OVER_ICONS=1` 可在图标上同时转发给壁纸（此时桌面图标也会同时收到真实鼠标事件，后续设置界面会接管该开关）。
- **坐标与注入**：屏幕物理像素 → 显示器局部物理像素（支持副屏负坐标；多屏按每显示器一个宿主窗口/播放器条目的 per-monitor 布局设计），由 `WebPlayer::OnInput` 调用 `SendMouseInput`（MOVE / LEFT/RIGHT/MIDDLE DOWN/UP / WHEEL / LEAVE）；`CursorChanged` 事件中尽力 `SetCursor` 跟随页面光标。
- **限速**：鼠标移动最多每 16ms 转发一次（合并为最新位置）；按下/抬起/滚轮立即转发不丢失，发送前强制冲刷当前位置。日志默认只在“开始/停止向显示器转发”时各记一条，不刷屏。
- **调试**：`LWP_INPUT_LOG=1` 会记录每个转发事件（便于排查坐标/事件问题）。
- **限制**：跨屏 span/duplicate 布局未实现，多屏本机未实测；需壁纸包声明 `pointer` 权限（默认拒绝，见下文权限模型）；mpv 视频壁纸不接收鼠标输入。

### 权限模型与安全策略（Step 4）

壁纸页面视为不可信内容：能力只能在壁纸包 `wallpaper.json` 的 `permissions` 中声明（**默认全部拒绝**）；启动日志会记录权限模型与授权来源，权限决策（权限请求/安全拦截）写日志但不记录按键内容或音频内容。当前无设置界面，后续 UI 可在 manifest 之上叠加用户开关。

| 权限 | 生效行为 |
|---|---|
| `pointer` | InputRouter 才向页面转发鼠标（移动/按键/滚轮/拖拽）；未授予时鼠标事件不转发（单文件自定义 HTML 没有 manifest → 默认无此权限） |
| `keyboard` | InputRouter 注册 RawInput 键盘（被动捕获，不拦截系统按键）并经协议 v2 `key` 消息 + 自动注入的 DOM 适配脚本合成 `KeyboardEvent` |
| `microphone` | WebView2 `PermissionRequested`：仅 `https://wallpaper.local/` 来源且声明本权限时允许 `MICROPHONE`；其他来源/未声明/其他权限一律拒绝（不写入浏览器配置档） |
| `network` | 允许页面访问外部 `http/https/ws/wss` 资源及本地/回环网络权限；未授予时外部网络请求返回 403 |
| `system-audio` | 允许推送 `audio` 频谱事件（见 Step 3） |

**键盘交互（`keyboard`）**：

- 仅当桌面本身激活（前台窗口为 `Progman`/`WorkerW`，如点击桌面或 Win+D）且未暂停时转发；普通应用窗口有焦点时不转发；暂停/切走桌面/权限关闭/重挂时会为已按下的键补发 `KeyUp`，避免页面认为按键卡住。
- 不拦截系统按键（RawInput 被动接收，系统照常收到按键）；不转发 Win 键及 Win 组合、`Alt+Tab`、`Alt+F4`、`Alt+Esc`、`Ctrl+Shift+Esc`、IME 处理键（`VK_PROCESSKEY`/`VK_PACKET`）等。
- 协议 v2 `key` 消息：`{"version":2,"type":"key","event":"down"|"up","key":"a","code":"KeyA","keyCode":65,"repeat":false,"shiftKey":false,"ctrlKey":false,"altKey":false,"metaKey":false}`；宿主同时向该页面注入小脚本，把 `key` 消息合成 `window`/`document` 上的 `KeyboardEvent`（`isTrusted=false`）。不追求完整浏览器快捷键/IME 组合输入语义，仅面向 opt-in 壁纸。
- 安全：不记录任何按键内容日志（即使 `LWP_INPUT_LOG=1` 也不记录键盘事件）。

**麦克风（`microphone`）**：

- 页面直接使用 `navigator.mediaDevices.getUserMedia({ audio: true })`；宿主在 `PermissionRequested` 中按“虚拟主机来源 + manifest 权限”决定允许/拒绝，并设置 `SavesInProfile=false`（权限不写入配置档，撤销后下次即拒绝）。
- 仍依赖 Windows 隐私设置“允许桌面应用访问麦克风”；系统层拒绝时 `getUserMedia` 返回 `NotAllowedError`，页面可捕获并上报，宿主日志记录可理解的拒绝/错误信息（不记录音频内容）。

**默认安全策略（所有页面强制）**：

- 顶层导航仅允许 `https://wallpaper.local/`；外链导航取消并告警（`network` 权限也不放开顶层导航）。
- 新窗口/弹窗（`window.open`、`target=_blank`）一律拒绝（`NewWindowRequested Handled=TRUE`）。
- 下载一律取消（`DownloadStarting Cancel=TRUE`）。
- 禁用上下文菜单、DevTools、脚本对话框（`alert/confirm/prompt`）、状态栏、缩放；保留 WebMessage 供协议 v2 使用。
- 外部网络请求未授权时 `WebResourceRequested` 返回 403 并告警（每条目每类一次）。

### 系统能力与自动暂停（Step 3）

- **自动暂停（PauseState 聚合）**：暂停原因有 `user`（`Ctrl+Alt+P`）、`fullscreen`（前台窗口覆盖整块显示器，如全屏视频/无边框游戏）、`battery`（电池供电，未接电源）、`locked`（会话锁定）、`remote`（远程桌面）；**任一原因存在即暂停**，全部解除后自动恢复。暂停时 Web/视频播放器同步暂停，Web 页面收到 `state`（含 `reasons`）且停止接收 `audio`，`InputRouter` 停止转发鼠标。每 500ms 巡检一次条件；`WM_WTSSESSION_CHANGE` 驱动锁屏/解锁，`WM_POWERBROADCAST`/`WM_DISPLAYCHANGE` 即时刷新。
- **系统音频频谱（AudioBus）**：壁纸包声明 `"system-audio"` 权限时启动独立采集线程：默认输出设备 WASAPI loopback → 声道平均降混 → 重采样 48kHz → Hann 窗 2048 点 FFT → 128 个对数频段（20Hz–16kHz）归一化 [0,1]，约 30Hz 更新；默认设备切换/失效自动重建采集；无设备/静音时输出全 0 帧。页面上报 `ready` 且未暂停时才会收到 `audio` 事件。系统静音/音量为 0 时频谱接近 0；独占模式音频不经过 loopback。
- **壁纸属性（PropertyStore）**：`wallpaper.json` 的 `properties` 定义解析后，当前值保存在 `%APPDATA%\LiveWallpaper\settings.json`（首次运行自动生成，可用文本编辑器手改）：

  ```json
  {
    "version": 1,
    "wallpapers": {
      "step3-viz": { "properties": { "gain": 1.6, "color": "#33ddff", "mode": "ring" } }
    }
  }
  ```

  App 看门狗每 500ms 检查文件修改并热加载（校验类型/范围，非法值回退默认值并告警）；页面 `ready` 时收到完整 `properties` 事件，之后每次变更实时推送。当前无设置界面，后续设置 UI 通过 `PropertyStore::SetValue` 修改。

| 热键 | 作用 |
|---|---|
| `Ctrl+Alt+Q` | 退出程序（销毁宿主窗口与 mpv 子进程，桌面恢复原样） |
| `Ctrl+Alt+R` | 强制重新挂载（验证恢复逻辑） |
| `Ctrl+Alt+P` | 切换用户暂停原因（与其他自动暂停原因聚合；见“系统能力与自动暂停”） |

### JS 事件协议 v2（Web 壁纸）

消息均为 JSON 对象，宿主发送 `version: 2`，接收 `version: 1/2`（兼容旧页面）；WebView2 JS 桥为 `window.chrome.webview`。宿主侧使用 `src/common/json` 完整解析/序列化，非法 JSON / 非对象 / 缺少 `type` / 不支持的版本 / 未知类型只写告警日志并忽略，不会崩溃。

宿主 → JS：

| 消息 | 含义 |
|---|---|
| `{"version":2,"type":"state","paused":bool,"reasons":["user",...],"fpsLimit":30}` | 暂停/恢复 + 生效的原因列表（`user`/`fullscreen`/`battery`/`locked`/`remote`）+ 动画帧率上限（0=不限，宿主动态下发） |
| `{"version":2,"type":"properties","values":{...}}` | 属性当前值快照（页面 `ready` 时及每次变更） |
| `{"version":2,"type":"audio","bands":[128 个 0..1 数值]}` | 系统音频频谱（约 30Hz；需 `system-audio` 权限；暂停时不发送） |
| `{"version":2,"type":"system","time":{...},"power":{...},"display":{...},"session":{...},"fullscreen":bool}` | 系统状态（约 1Hz 或变化时）；`time` 含 `unixMs/utcOffsetMinutes/year/month/day/hour/minute/second/weekday`，`power` 含 `onAc/hasBattery/batteryPercent/charging`，`display` 含 `count/width/height/dpi/scale`，`session` 含 `locked/remote` |
| `{"version":2,"type":"key","event":"down"\|"up","key":"a","code":"KeyA","keyCode":65,"repeat":false,"shiftKey":false,"ctrlKey":false,"altKey":false,"metaKey":false}` | 键盘事件（需 `keyboard` 权限；仅桌面激活时发送；注入脚本会再合成 DOM `KeyboardEvent`） |

JS → 宿主：

| 消息 | 含义 |
|---|---|
| `{"version":1\|2,"type":"ready","video":{...}}` | 页面就绪（`video` 可选）；宿主回发当前 `state`/`properties`/`system`，之后开始推送 `audio` |
| `{"version":1\|2,"type":"state","paused":bool}` | 页面回传执行暂停/恢复后的真实状态（仅日志） |
| `{"version":1\|2,"type":"error","message":"..."}` | 视频/页面错误 |

`key` 已在 Step 4 实现；未知命名空间 `media`/`pointer` 预留给后续步骤。宿主在收到 `ready` 后自动同步状态，因此重挂/Explorer 重启后暂停原因、属性值和系统快照不丢失。

日志位于 `%LOCALAPPDATA%\LiveWallpaper\logs\app.log`（超过 1 MiB 轮转为 `app.old.log`）；壁纸包加载结果、mpv 启动命令、IPC 事件、播放器/宿主服务状态切换、暂停原因聚合都会记录（音频频谱不逐帧写日志）。

## 代码结构

```
src\
  common\     日志（log）、JSON 解析/序列化（json）、编码转换（text）
  core\       主服务（app）、壁纸包（wallpaper_package）、暂停原因聚合（pause_state）、属性存储（property_store）
  host\       桌面挂载层（desktop_layer）、DComp 渲染宿主（render_host）、鼠标输入路由（input_router）、
              系统音频频谱（audio_bus）、系统状态总线（system_bus）
  players\    player（Player 抽象接口）、player_registry（按壁纸包 type 创建）
    web\      web_player（WebView2 composition hosting，协议 v2 事件）
    video\    video_player（mpv 子进程 + JSON IPC，video/gif 共用）
    image\    picture_player（静态图片：IDesktopWallpaper 系统壁纸）
  ui\         设置界面占位（后续阶段）
  ui_app\     MSLiveWallpaper 桌面应用（main / ui_app 窗口托盘 WebView2 宿主与核心集成 / core_client 核心子进程 IPC / autostart 开机自启动 / store 库与设置 / thumbnail 缩略图）
assets\       壁纸资源（default_wallpapers 内置示例壁纸包；ui 界面 HTML/CSS/JS 与图标；本地视频不入库）
wallpapers\   用户导入的壁纸包（默认存储位置；.gitignore 忽略，不入库）
scripts\      开发辅助脚本（下载 WebView2 SDK / mpv）
```

详细架构、踩坑记录、验证记录与路线图见 [HANDOFF.md](HANDOFF.md)；Phase 1 后续落地顺序（壁纸包/Player 接口/输入/音频/协议/多进程）见 [docs/PHASE1_PLAN.md](docs/PHASE1_PLAN.md)；UI 原型说明见 [docs/UI_PROTOTYPE.md](docs/UI_PROTOTYPE.md)。
