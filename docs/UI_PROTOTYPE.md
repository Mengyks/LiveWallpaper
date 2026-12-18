# MSLiveWallpaper 桌面应用说明（UI + 核心壁纸服务整合）

> 更新日期：2026-12-17
> 对应需求：`assets/prototype/壁纸软件原型.png`、`壁纸内容原型.png`、`壁纸软件原型要求.txt`
> 产物：`build/bin/MSLiveWallpaper.exe`（唯一入口：主界面 + 托盘 + 核心壁纸服务管理）

`MSLiveWallpaper.exe` 现在把界面和真正的壁纸引擎合并成一个使用入口：**启动后自动拉起核心 `LiveWallpaper.exe --managed`（隐藏窗口），并把桌面壁纸切换为上次应用的壁纸**；界面里的「应用 / 暂停 / 音量 / 静音 / 属性设置」会实时下发到核心，直接控制真实桌面壁纸。关闭主界面只隐藏到托盘、桌面壁纸继续播放；托盘「退出」才会同时停止核心与 mpv。

## 1. 架构

```
MSLiveWallpaper.exe（UI 进程）
  ├─ 主窗口（Win32 + WebView2，加载 assets/ui）—— 壁纸库/过滤/搜索/预览/属性/快速控制
  ├─ 实时预览 iframe（右侧预览壁纸 + 底部放大的当前壁纸预览）
  ├─ CoreClient：CreateProcess 启动子进程，匿名管道重定向 stdin/stdout，
  │              JSON 行协议双向通信，作业对象 KILL_ON_JOB_CLOSE
  ├─ 托盘图标 + 右键菜单 / 全局热键 Ctrl+Alt+P、Ctrl+Alt+M / 单实例
  └─ 设置持久化（%APPDATA%\MSLiveWallpaper\settings.json）、开机自启动（HKCU Run）、缩略图服务
        │ stdin: applyWallpaper / setProperty / setPaused / setVolume / setMuted / shutdown
        │ stdout: status（当前壁纸/用户暂停/聚合暂停/reasons/音量/静音）/ error
        ▼
LiveWallpaper.exe --managed [--wallpaper <包目录>]（核心壁纸服务子进程）
  ├─ 桌面挂载层 DesktopLayer / RenderHost（D3D11 + DComp 挂载到桌面图标层下方）
  ├─ PauseState（user/fullscreen/battery/locked/remote 聚合）→ 自动暂停仍生效
  ├─ InputRouter（鼠标/键盘交互，按 manifest permissions） / AudioBus / SystemBus / PropertyStore
  ├─ RemotePlayer（Player 接口代理；stdin/stdout JSON 行 IPC、作业对象、崩溃检测与退避重启）
  │     └─ LiveWallpaper.exe --player-host（独立 PlayerHost 子进程，每壁纸实例一个）
  │          ├─ 在核心宿主窗口内创建渲染子窗口（WS_CHILD，跨进程父窗口）
  │          ├─ web → WebPlayer（子进程本地 D3D11/DComp + WebView2 composition hosting，协议 v2）
  │          ├─ video/gif → VideoPlayer（mpv 嵌入子窗口，命名管道 IPC）
  │          └─ image → PicturePlayer（IDesktopWallpaper 系统壁纸）
  └─ 受管模式：不注册 Ctrl+Alt+Q/R/P 核心热键（由 UI 统一处理）；stdin 关闭时自动退出
```

- UI 进程崩溃 / 被强制结束时：作业对象自动结束核心进程（桌面恢复）；核心意外退出时 UI 会在退避后**自动重启核心并恢复当前壁纸/属性/音量/暂停状态**。
- 核心也仍可独立运行（不带 `--managed` 时保持原有 Ctrl+Alt+Q/R/P 热键与行为）。

## 2. 构建与运行

```bat
cmd /c build.bat
build\bin\MSLiveWallpaper.exe                 :: 正常启动（打开主界面 + 自动启动桌面壁纸）
build\bin\MSLiveWallpaper.exe --autostart     :: 开机自启动模式：不显示主界面，直接托盘常驻 + 桌面壁纸
build\bin\MSLiveWallpaper.exe --library <dir> :: 附加壁纸库目录（可重复，测试用）
```

- `LiveWallpaper.exe` 必须与 `MSLiveWallpaper.exe` 位于同一目录（可用环境变量 `LWP_CORE_EXE` 覆盖核心路径）；`mpv/` 与 `assets/` 随构建复制到 `build/bin/`。
- 单实例：已有实例运行时，普通二次启动会把已有窗口唤到前台；`--autostart` 触发的二次启动静默退出。
- 日志：UI `%LOCALAPPDATA%\MSLiveWallpaper\logs\app.log`；核心 `%LOCALAPPDATA%\LiveWallpaper\logs\app.log`。
- 开发调试环境变量：`MSLWP_UI_DEVTOOLS=1`、`MSLWP_UI_DEBUG_PORT=<port>`（远程调试端口）。

## 3. 界面布局（对应两张原型图）

```
┌──────────────────────────────────────────────────────────────────────┐
│ [软件设置：设置 | 导入]                              ■ MSLiveWallpaper │ 顶部栏
├──────────┬───────────────────────────────────────┬───────────────────┤
│ 过滤栏   │ 搜索栏                      排序 [▼] ↓│ 实时预览壁纸      │
│ [✓]全部  │ ┌────────┐ ┌────────┐ ┌────────┐      │ ┌───────────────┐ │
│ [ ]视频  │ │ 缩略图 │ │ 缩略图 │ │ 缩略图 │      │ │ 动图 iframe   │ │
│ [ ]Web   │ └────────┘ └────────┘ └────────┘      │ └───────────────┘ │
│ [ ]交互型│   (悬停显示名称；右下角：✓ 选中 / ◉ 已应用)  │ 标题 / ID / 标签 │
│ [ ]音频  │ …… 3 列网格，分页（每页 9 项）          │ 设置内容（仅选中显示）│
│          ├───────────────────────────────────────┤ [应用] [取消]     │
│ 匹配/总数│ 第 X / Y 页 · 共 N 项       [‹][1][2][›]│                  │
├──────────┴───────────────────────────────────────┴───────────────────┤
│ 当前壁纸实时预览（放大 188×106，悬停显示播放/暂停）│ 设置面板：暂停/继续·音量·静音 │
└──────────────────────────────────────────────────────────────────────┘
```

- **样式**：全部区域、卡片、预览图、按钮、输入框为直角；面板间 2px 分隔缝；壁纸网格 4px 紧密间距；唯一圆形是已应用壁纸右下角的“圈”。
- **深色 / 亮色主题**：设置弹窗切换，立即生效并持久化，同步切换 Win11 标题栏深浅色。
- **过滤栏**：全部 / 视频 / Web / 交互型（pointer/keyboard/microphone）/ 音频响应（system-audio）；“方框 + 标签占一行”，选中打勾；多选并集，显示各类数量与匹配/总数。
- **搜索 / 排序 / 分页**：按标题/ID/类型实时过滤；排序 添加时间 / 名称 / 类型 + 升降序；每页 9 项，分页按钮与页码。
- **壁纸卡片**：网格仍使用静态低内存缩略图；**无预留黑框**（卡片高度 = 缩略图高度），悬停/聚焦时在预览图底部弹出半透明黑框显示壁纸名称；选中右下角 ✓ 且悬停与选中的卡片都会微微放大（`scale(1.045)` + 阴影）；已应用右下角 ◉；同时选中并显示。悬停/聚焦时左上角显示蓝紫粉渐变四角星（收藏，收藏后常显并置顶）、右上角显示红色叉（删除，宿主弹窗确认后物理删除；卡片内按钮不触发选中）。
- **收藏 / 删除 / 拖放导入**：收藏保存到 `settings.json` 的 `favorites`，收藏组置顶（组内仍按当前排序方式）；删除经宿主 `MessageBox` 确认后物理删除壁纸包目录（当前壁纸自动切换/回退后再删，避免文件占用）；中间壁纸区支持把图片/动图/视频/HTML 文件直接拖入导入（拖入显示“松开以导入壁纸”遮罩，使用 WebView2 `postMessageWithAdditionalObjects` + `ICoreWebView2File` 获取真实路径）。顶栏品牌图标随深色/亮色主题切换反色图标；`.exe` 图标嵌入 `app.ico`。
- **右侧预览壁纸**：选中后显示**实时动图**（真实壁纸页面或视频播放页通过 iframe 运行），悬停出现暂停/播放按钮；设置内容仅选中后显示；「应用」把选中壁纸真正设到桌面（已是当前壁纸时禁用并显示“已应用”）；「取消」取消选中并销毁预览 iframe。
- **底部当前壁纸**：预览区域放大为 188×106 的实时动图（与右侧相同机制，**独立暂停状态**）；旁边显示标题与状态（播放中 / 已暂停 / 已暂停（系统）/ 已静音 + 音量值）；右侧快捷控制：暂停/继续、音量滑块、静音、热键提示。

- **窗口尺寸与响应式**：初始窗口逻辑 **900×640**、最小 760×520（≤1040px / ≤860px 两档媒体查询自动收窄三栏与底栏预览、隐藏副标题与热键提示、860 以下壁纸网格变 2 列）。早期 1060×700 逻辑尺寸在 200% 缩放屏幕上占 2120×1400 物理像素，几乎盖满 2560×1600 屏幕导致其他软件和桌面被挡住、用户难以点击；缩小后四周保留可点击的其他窗口/桌面区域。
- **应用内右键菜单**：主界面背景右键弹出「刷新壁纸库 / 打开设置 / 隐藏到托盘 / 退出程序」；壁纸卡片右键弹出「应用壁纸（已应用时禁用）/ 取消选择 / 刷新壁纸库」；输入框不拦截；自绘直角样式，点击外部 / Esc / 滚动关闭（宿主的 WebView2 原生右键菜单保持禁用）。

## 4. 托盘、热键与暂停/音量语义

- 关闭主窗口 → 隐藏到托盘（首次气泡提示）；**核心壁纸服务继续运行**，桌面壁纸不变。
- 左键单击/双击托盘图标 → 显示主界面。
- 右键托盘菜单：打开/隐藏主界面、暂停壁纸/继续壁纸（`Ctrl+Alt+P`）、静音（`Ctrl+Alt+M`）、音量 ▸（当前音量 + 0/20/40/60/80/100%）、切换壁纸 ▸、设置...、退出。
- **退出**（托盘菜单/设置弹窗/界面 quit）→ 先向核心发送 `shutdown`，核心卸载壁纸并结束 mpv，再退出 UI，桌面恢复原样。
- 全局热键由 UI 进程注册；受管模式下核心不再注册 Ctrl+Alt+Q/R/P，避免冲突。`Ctrl+Alt+M` 被其它程序占用时仅告警并自动从菜单隐藏快捷键提示。
- **真实壁纸与实时预览的暂停隔离**：
  - 真实壁纸暂停来自核心 `PauseState`（`user` 手动 + 自动 `fullscreen/battery/locked/remote` 聚合）。UI 的暂停/继续按钮、托盘菜单和 `Ctrl+Alt+P` 都控制 `user` 原因；核心在聚合暂停状态变化时通过 `status` 事件回传 `paused`（聚合）与 `reasons`，界面状态栏据此显示“已暂停”或“已暂停（系统）”，而按钮/勾选反映用户暂停意图。
  - 右侧预览与底部预览各自维护独立的预览暂停状态（悬停点击按钮切换），**不会**暂停真实壁纸，真实壁纸的暂停也**不会**停住预览动图。
- **音量/静音**：
  - `WebPlayer` 向所有页面注入音量适配脚本：接收协议 v2 `{"version":2,"type":"volume","volume":0..100,"muted":bool}`，实时设置页面里所有 `<video>/<audio>` 的 `muted/volume`（含动态添加的媒体元素）；页面 ready 时补发当前值。
  - `VideoPlayer`（mpv）通过命令行 `--mute/--volume` 与 mpv IPC `set_property volume/mute` 实时应用；重挂/新进程自动带当前值。
  - 音量作用于媒体播放（HTML media / mpv），纯 Canvas/WebAudio 合成的声音不在控制范围内。
- 左侧/中间卡片网格**不播放动图**，只有右侧预览与底部当前壁纸是实时预览，控制资源占用；主窗口隐藏到托盘或最小化时，UI 通过 `hostVisibility` 消息让两个预览 iframe 暂停（不改变各自手动暂停状态），恢复显示时还原。

## 5. 开机自启动

- 设置弹窗新增「开机自启动」开关：状态以注册表为准（`HKCU\Software\Microsoft\Windows\CurrentVersion\Run` 下值 `MSLiveWallpaper`）。
  - 开启：写入 `"<当前 MSLiveWallpaper.exe 完整路径>" --autostart`；同时清除 `Explorer\StartupApproved\Run` 中同名禁用标记（任务管理器里被禁用过的情况，重新开启后恢复生效）。
  - 关闭：删除 Run 值与 StartupApproved 标记。
  - 读取：Run 值存在且未被 StartupApproved 标记禁用 → 显示“已开启”。
- 开启状态下每次启动会按当前 exe 路径刷新启动项（程序移动目录后自动校正）。
- `--autostart` 启动：主窗口不显示，托盘图标常驻，**核心壁纸服务照常启动并恢复上次应用的桌面壁纸**；点击托盘图标可打开主界面。
- 仅当前 Windows 用户生效，使用 HKCU 不需要管理员权限。

## 6. 实时预览实现细节

1. **虚拟主机映射**：每个壁纸包目录映射到独立虚拟主机 `pkg-<id哈希>.mslivewallpaper.local`（`ICoreWebView2_3::SetVirtualHostNameToFolderMapping`，扫库/导入/重扫时增量补充）。
   - `web` 类型：iframe 直接加载 `https://pkg-…mslivewallpaper.local/<entry>`；
   - `video` 类型：iframe 加载受信任包装页 `https://mslivewallpaper.local/video-preview.html?src=<编码后的视频 URL>`（`<video muted autoplay loop>` 铺满）；
   - `image` / `gif` 类型（`previewKind:"image"`）：直接用 `<img>` 加载入口文件 URL（静态图片铺满显示，GIF 由浏览器原生播放动画，无 iframe/暂停覆盖层）。
2. **iframe 安全与交互**：`sandbox="allow-scripts allow-same-origin"`（禁止顶层跳转/弹窗/表单等）、`pointer-events:none`（交互交给外层容器和覆盖按钮）；主 UI WebView2 拒绝所有 `PermissionRequested` 与新窗口请求。
3. **注入桥接脚本**（`AddScriptToExecuteOnDocumentCreated`，仅子帧生效）：
   - 为子帧提供 `chrome.webview` 桥（`postMessage/addEventListener` 转成 `parent.postMessage` 互转），让壁纸页面在预览中也可收发协议 v2 消息；父页面通过 `ready` 消息得知页面就绪后下发 `properties` 初始值，并在属性修改时实时重发。
   - 通用预览暂停：暂停时冻结 `requestAnimationFrame` 队列、`pause()` 页面媒体、暂停 CSS 动画并跳过 `setInterval` 回调；恢复时续播已暂停媒体并冲刷 rAF 队列。
4. **父页面（app.js）管理**：两个预览插槽 `selected` / `current` 各自维护 iframe、壁纸 id、暂停标志、属性快照键；壁纸切换时重建 iframe，同壁纸时只增量推送 `properties`；属性控件 `input/change`、文件选择回写、宿主 `values/state` 消息都会触发预览同步。
5. **壁纸页面协议适配**：11 个示例壁纸包（aurora/starfield/audio-bars/neon-clock/matrix-rain/ripple-grid/ocean-waves/fireflies/bokeh-drift/synthwave-grid/lava-lamp）全部升级为：
   - 注册 `chrome.webview` 监听 → 上报 `ready` → 接收 `properties` 并实时更新颜色/速度/数量/模式/字号/配色等；
   - 接收 `state`（真实核心暂停）时冻结自身动画（`hostPaused`），不与预览桥接的暂停机制混用；
   - 没收到宿主消息时使用 manifest 默认值（直接打开、缩略图抓帧仍正常）。
6. **缩略图**（卡片网格仍使用，沿用原方案）：包内 `thumbnail`（SVG 直接用；光栅图 WIC 缩放缓存 480px 宽 JPEG）；无缩略图时隐藏 WebView2 抓首帧生成 480px 宽 JPEG 缓存到 `%LOCALAPPDATA%\MSLiveWallpaper\thumbnails`；`video` 类型包经 `capture.html` 抓视频首帧；单文件导入的图片/GIF 清单直接把 `thumbnail` 指向入口文件（走 WIC 首帧缩放）。

## 6.1 单文件导入与壁纸库存储位置（2026-12-17）

- **顶部「导入」→ 壁纸文件选择**（支持多选；支持 `.jpg/.jpeg/.png/.bmp/.tif/.tiff` 静态图片、`.gif` 动图、`.mp4/.webm/.mkv/.mov/.m4v/.avi` 视频、`.html/.htm` 网页）：
  - 每个文件在用户壁纸库生成自包含包目录 `<userWallpapers>/<id>/`（文件副本 + 生成的 `wallpaper.json`）；重名 id 自动追加 `-2`/`-3`；
  - 单文件导入成功后直接应用为当前壁纸（多选只入库并提示数量）；
  - **HTML**：按 Lively 做法，弹确认框显示所在文件夹/文件数/大小，确认后把整个所在文件夹复制进壁纸包（保留相对路径的 CSS/JS/图片等资源），`permissions` 默认空；若目录中已有 `wallpaper.json` 则按壁纸包目录导入；防止整体复制包含壁纸库自身的上层目录。
  - 原有「导入壁纸包文件夹…」移入设置弹窗的「壁纸库」区域。
- **新增壁纸类型**：
  - `image`：`PicturePlayer`（`src/players/image/picture_player.*`）通过 Windows `IDesktopWallpaper`（`SetPosition(DWPOS_FILL)` + `SetWallpaper(NULL, path)`）直接设为系统桌面壁纸，零常驻 CPU/内存；退出程序后图片保持为 Windows 壁纸（与 Lively 一致，不恢复原壁纸）。
  - `gif`：`PlayerRegistry` 映射到现有 `VideoPlayer`（mpv 循环播放；Lively 同样用 mpv 播 GIF）。
  - `video`/`web` 不变；UI 的 `typeLabel` 增加「图片/动图」，过滤栏新增「图片」分类（image/gif 归入）。
- **壁纸库位置**：
  - 内置示例包目录改名：`assets/default_wallpapers`（原 `assets/wallpapers`）；
  - 用户导入库默认：开发布局（存在 `<repo>/assets/default_wallpapers`）为项目根 `wallpapers/`（已加入 `.gitignore`）；其他/安装布局回退 `%APPDATA%\MSLiveWallpaper\wallpapers`；
  - 设置弹窗「壁纸库」新增「更改存储位置…」：选择新目录（不可与当前库/内置资源目录互相包含）→ 若旧库非空询问是否迁移（是：移动现有壁纸后切换；否：仅切换位置）→ 写入 `settings.json` 的 `wallpaperDir`（自定义时持久化，重启保持）→ 重扫、刷新缩略图与预览映射，并把当前用户库壁纸按新路径重新下发给核心。
- **验证**：见第 9 节验证记录。

## 6.2 壁纸重命名与帧率上限设置（2026-12-17）

- **壁纸重命名**：
  - 入口：右侧「设置内容」顶部固定显示「壁纸名称」输入框 +「重命名」按钮（Enter 提交 / Esc 取消）；卡片右键菜单新增「重命名壁纸」（选中并聚焦输入框）。
  - 实现：`Store::RenameWallpaper` 校验（去首尾空白、不可为空、≤64 字符、拒绝控制字符）后更新内存中的 `pkg.title` 并把 `id → 标题` 覆盖写入 `settings.json` 的 `titles` 对象；`ScanLibraries` 扫描时自动应用覆盖（对内置 `default_wallpapers` 与用户库都有效，不修改包内 `wallpaper.json`，也不会触发缩略图重生成）。
  - 宿主消息 `renameWallpaper{id,title}` → 保存、`SendState`、托盘提示更新、Toast「已重命名壁纸」；重启/重扫保持。
- **帧率上限**：
  - UI：设置弹窗新增「壁纸帧率上限」分段按钮 15 / 24 / 30 / 60 / 不限（默认 30，0=不限）；`Store` 持久化 `settings.json` 的 `fpsLimit`，状态通过 `state.app.fpsLimit` 下发；切换时发宿主消息 `setFpsLimit{fps}`。
  - 核心：UI 经 IPC `setFpsLimit{fps}` 下发（启动/核心重启时在 `SendInitialCoreState` 首条发送）；`App::fpsLimit_`（默认 30）在 `InstallWallpaper` 创建播放器后调用 `Player::SetFrameLimit`；`WebPlayer::SetFrameLimit` 更新 `frameLimitFps_` 并通过协议 v2 `state.fpsLimit` 向已就绪页面广播（页面 ready 时自动同步）。
  - 注入脚本：`kFrameLimitScript`（核心 Web 壁纸）与 `kPreviewBridgeScript`（UI 预览 iframe）改为动态门限——默认 30fps，收到 `fpsLimit` 后更新 `gateMs = 1000/fps - 1`（0=不限，直接跟随原生 rAF）；暂停冻结逻辑不变。
  - 验证摘要（预览 iframe CDP 实测 165Hz 屏）：设置 15 → 15 次/1065ms；30 → 28 次/1010ms；60 → 56 次/1003ms；不限 → 166 次/1007ms（vsync 取整）；核心日志确认 WebPlayer 收到 `state.fpsLimit` 并广播 `通知 1 个就绪页面`。
  - 限制：只约束 JS `requestAnimationFrame`（Web 动画与预览），CSS/Web Animations 与 `<video>`/GIF/mpv 视频按自身帧率；`state` 新增 `fpsLimit` 字段向后兼容（旧页面忽略）。

## 6.3 内存优化：UI WebView2 隐藏释放 / 惰性创建与核心暂停降内存（2026-12-17）

- **UI 进程（`src/ui_app/ui_app.{h,cpp}`）**：
  - 隐藏到托盘、最小化、隐藏启动统一走 `OnUiHidden()`：发送 `hostVisibility(false)`、暂停预览、对 UI WebView2 调用 `TrySuspendAsync`（先 `put_IsVisible(FALSE)` + `MemoryUsageTargetLevel LOW`），并启动 10 秒释放计时器（`kTimerUiRelease`）；隐藏期间 `SendToUiRaw` 跳过发送、缩略图队列暂停。
  - 隐藏超过 10 秒且缩略图任务不忙时 `ReleaseUiWebView()`：移除事件订阅、`controller->Close()`、释放 `env_` 并 `thumbs_.Shutdown()`（先释放缩略图服务持有的同一环境引用，浏览器/GPU/渲染进程才会完全退出），重置 `uiReady_`/`webViewInitStarted_`；用 `webViewGeneration_` 过滤过期异步回调。
  - 重新显示走 `OnUiShown()`：未初始化则惰性 `InitWebView()`（`--autostart` 隐藏启动在 Run 中完全跳过 InitWebView）；未释放则 `ResumeUiWebView()`（`Resume` + Normal + `put_IsVisible(TRUE)`）并 `SendHostVisibility(true)` + `SendState()`；释放后重建约 2–3 秒内由 `ready` 握手恢复状态与缩略图队列。
  - `permissionToken_`/`newWindowToken_` 改为成员并在释放/WM_DESTROY 移除；`ProcessThumbQueue` 在隐藏时停表。
- **核心进程（`src/players/web/web_player.{h,cpp}`）**：
  - 暂停时对 `ICoreWebView2_19::put_MemoryUsageTargetLevel(LOW)`；恢复时 `NORMAL`。
  - 仅当暂停原因包含 `locked`（锁屏，桌面不可见）时，额外 `controller->put_IsVisible(FALSE)` + `TrySuspendAsync` 挂起页面，恢复时 `Resume()` + `put_IsVisible(TRUE)` 并重发 `state`；`fullscreen`/用户/电池暂停不隐藏页面（避免 85% 大窗口等露出区域看到下层桌面），只冻结 rAF + 低内存目标。页面 ready / NavigationCompleted 成功时都会检查并挂起。
- **验证（本机 26H2，2560×1600@200%）**：
  - 正常可见（用户视频壁纸，UI 可见）：总计 WS ≈ 1000–1048MB / 私有 ≈ 1.18–1.20GB；隐藏到托盘 1 秒后（挂起）：WS ≈ 899MB / 私有 ≈ 1005MB；10 秒后释放 UI WebView2：总 WS ≈ 461MB / 私有 ≈ 657MB（UI 进程树仅剩 MSLiveWallpaper + 核心 + mpv），再次打开 2.4 秒就绪并恢复状态（原名/重命名/缩放/当前壁纸正常）。
  - 正常可见（`ripple-grid` Web 壁纸 + 底部当前预览）：总 WS ≈ 1143MB / 私有 ≈ 895MB；隐藏 1 秒：WS ≈ 1094MB / 私有 ≈ 821MB；10 秒后：WS ≈ 675MB / 私有 ≈ 513MB；再打开恢复 ≈ 1195MB / 私有 ≈ 908MB，UI 状态/缩略图/预览正常。
  - `--autostart` 隐藏启动（视频壁纸）：不创建 UI WebView2，总 WS ≈ 398MB / 私有 ≈ 617MB（此前对照约 1000–1120MB）；首次打开主界面才创建 WebView2（约 2.4 秒就绪）。
  - 核心挂起：模拟锁屏消息（`WM_WTSSESSION_CHANGE` 7）→ 日志 `WebPlayer：display=0 页面已挂起（暂停时降低内存占用）`；解锁（8）→ `页面已恢复（解除暂停）` 并重发 `state paused=true reasons=[fullscreen]`；全屏暂停/恢复切换验证同样通过（恢复后页面继续渲染）。
  - 最小化/还原窗口同样触发挂起/释放/重建并恢复状态。
- **限制**：隐藏后释放 UI WebView2 约需等待 10 秒（期间先挂起）；再次打开主界面需约 2–3 秒重建 WebView2；隐藏期间缩略图队列暂停、Toast 不显示（重新显示后只恢复状态）；核心 `TrySuspend` 仅在锁屏时隐藏页面，因此全屏/用户暂停只降低内存目标、不释放渲染进程；静态图片/GIF/mpv 视频不涉及核心 WebView2。

## 6.4 播放器子进程隔离与预览加载修复（2026-12-17）

- **播放器子进程隔离**：核心 `LiveWallpaper.exe --managed` 不再同进程运行播放器实现，保留 DesktopLayer/RenderHost/InputRouter/AudioBus/SystemBus/PauseState/PropertyStore/看门狗；`RemotePlayer` 代理启动 `LiveWallpaper.exe --player-host` 子进程（`src/players/remote_player.{h,cpp}`、`src/players/player_ipc.h`、`src/player_host/player_host.{h,cpp}`），经 stdin/stdout JSON 行 IPC 下发 `start/attach/detachAll/setPaused/setVolume/setFrameLimit/onInput/properties/audio/system/watchdog/shutdown`，子进程回报 `started/startFailed/active/window/error/log`。子进程在核心宿主窗口内创建自己的渲染子窗口（web 用子进程本地 D3D11/DComp + WebView2 composition hosting；mpv `--wid` 嵌入该窗口）；子进程崩溃/退出由核心检测，清理作业对象进程树并按 500ms→5s 退避重启、重发完整状态与全部显示器 attach；连续 5 次异常停止重启保持演示动画。子进程日志写 `%LOCALAPPDATA%\LiveWallpaper\logs\player.log` 并旁路转发核心 `app.log`（`[player]` 前缀）。
- **预览加载慢/失败修复**：① UI 与 WebPlayer 的 WebView2 参数增加 `--disable-features=msSmartScreenProtection`——SmartScreen 对本地虚拟主机 URL 的导航节流在网络受限时每次固定等待约 2 秒（Chromium trace 确认 `SmartScreenNavThrottle` 2.012s）；关闭后预览 iframe 加载由 ~2020ms 降至 ~18–72ms，UI/核心页面导航也同步提速。② `UiApp::mappedPreviewHosts_` 改为 `mappedPreviewRoots_`（主机→包根目录），`SetupWebView`/`ReleaseUiWebView` 清空、目录变化时重新 `SetVirtualHostNameToFolderMapping`，修复 UI 隐藏 10 秒释放 WebView2 重建后预览 iframe 无法加载的问题。

## 6.5 UI 增强：收藏 / 物理删除 / 拖放导入 / 图标与卡片优化（2026-12-18）

- **Store/UiApp 能力**：`favorites` 持久化（`Store::IsFavorite/SetFavorite`、`state.wallpaper.favorite`、消息 `toggleFavorite{id}`）；`DeleteWallpaper` 安全校验目录位于已配置壁纸库根目录内后 `remove_all` 物理删除并清理 `titles/values/favorites`，消息 `deleteWallpaper{id}` 经宿主 `MessageBox` 确认；删除当前应用壁纸时先 `Store::ApplyWallpaper(回退项)` 或 `ClearAppliedWallpaper + 核心 IPC clearWallpaper`，用 `PendingDelete + kTimerDelete(120ms, 3.5s 超时)` 等待核心 `status.appliedId` 达到目标后再删除；`ImportDroppedFiles` 复用 `ImportWallpaperFiles`。
- **拖放**：`SetupWebView` 设置 `ICoreWebView2Controller4::put_AllowExternalDrop(TRUE)`；`WebMessageReceived` 通过 `ICoreWebView2WebMessageReceivedEventArgs2::get_AdditionalObjects` 遍历 `ICoreWebView2ObjectCollectionView` 并 QI `ICoreWebView2File::get_Path` 取真实路径；页面监听 `#libraryPanel` 的 `dragenter/dragover/dragleave/drop`、显示 `#dropOverlay`，`window` 层拦截拖到其他区域时的默认导航。
- **图标**：`assets/ico` 源 JPG → `assets/ui/logo-light.png` / `logo-dark.png` / 多尺寸 `app.ico`；`resources/app.rc.in` 由 CMake 生成 `app_icon.rc` 嵌入两个 exe；`.brand-mark` 用 `--brand-logo`（深色 `logo-dark.png`、亮色 `logo-light.png`）。
- **卡片网格**：移除 `card-caption` 布局高度，改为绝对定位底部半透明黑框仅悬停/聚焦显示；`.card:hover` 与 `.card.is-selected` 均 `scale(1.045)`/z-index 2/阴影；`card-fav`/`card-delete` 按钮定位在左上/右上，悬停/聚焦显示（收藏星标常显），阻止冒泡。
- **验证**：CDP 验证卡片高度=缩略图高度、悬停透明度、选中 transform、收藏置顶与 settings.json 持久化、拖放遮罩与 `postMessageWithAdditionalObjects` 导入、删除确认框及物理删除（当前壁纸 fallback 与普通壁纸两条路径）、深色/亮色品牌图标切换；

## 7. 核心壁纸服务（LiveWallpaper.exe）改动

- **受管模式 `--managed`**：核心通过标准输入/输出与 UI 做 JSON 行 IPC（stdin 读取线程 + `PeekNamedPipe` 轮询，行命令投递到控制窗口消息循环；stdin 关闭 → 核心自动退出）；不注册 Ctrl+Alt+Q/R/P。
- **运行中切换壁纸**：`applyWallpaper` 先校验新包（失败保留旧壁纸），通过后停止旧播放器/输入/音频服务 → 创建并启动新播放器 → 初始化 PropertyStore 并应用 UI 下发的 `values` 覆盖 → 恢复音量/静音/暂停状态 → `RebuildDesktop` 重新挂载。同包（路径一致）时不重建播放器，只覆盖属性/音量/暂停。
- **属性**：`setProperty` 校验（与核心 PropertyStore 一致）→ 更新 `%APPDATA%\LiveWallpaper\settings.json` → `Player::OnPropertiesChanged` → WebPlayer 协议 v2 `properties` 广播到真实桌面壁纸页面；页面 ready 时自动补发。
- **音量/静音**：`Player::SetVolume(int,bool)` 虚拟接口；WebPlayer 注入音量脚本并按 `volume` 消息推送；VideoPlayer 用 mpv `volume/mute` 属性同步。核心独立运行时仍保持壁纸包 `arguments.muted` 的原始默认行为；由 UI 接管后以 UI 音量/静音为准。
- **状态上报**：`status` 事件包含 `appliedId/title/packageRoot/userPaused/paused/reasons/volume/muted/volumeControlled/playerActive`，在启动就绪、applyWallpaper、setPaused、setVolume、setMuted、暂停聚合变化时发送；失败时发送 `error{context,message}`。UI 用其校正本地状态（核心重启后重新下发完整状态）。
- 核心原有桌面挂载/看门狗/Explorer 重启恢复/全屏/电池/锁屏自动暂停/输入路由/音频采集/权限安全策略全部保留。

## 8. 代码结构

| 文件 | 说明 |
|---|---|
| `src/ui_app/main.cpp` | UI 入口：DPI、COM、独立日志、单实例、`--library` / `--autostart` 解析 |
| `src/ui_app/ui_app.{h,cpp}` | 主窗口、WebView2 宿主（`mslivewallpaper.local` + 各壁纸包预览虚拟主机、桥接脚本注入、权限/新窗口拒绝、缩略图资源响应）、托盘/热键、JS 消息桥（含 `importWallpaper` / `importWallpaperFolder` / `changeLibraryDir` / `renameWallpaper` / `setFpsLimit`）、核心服务管理与状态合并、`setAutostart` 处理、窗口可见性通知 |
| `src/ui_app/core_client.{h,cpp}` | 核心子进程管理：匿名管道、作业对象、读取线程、发送/关闭/退出等待 |
| `src/ui_app/autostart.{h,cpp}` | 开机自启动注册表读写（含 StartupApproved 状态） |
| `src/ui_app/store.{h,cpp}` | 路径（内置库 `assets/default_wallpapers`、可配置用户库）、壁纸库扫描、settings.json 读写（含 `wallpaperDir` / `titles` / `fpsLimit`）、属性校验、壁纸包/单文件导入、存储位置更改与迁移、壁纸重命名 |
| `src/ui_app/thumbnail.{h,cpp}` | WIC 缩放/编码、隐藏 WebView2 抓图、缓存清理 |
| `assets/ui/index.html` / `app.css` / `app.js` | 界面：布局、主题、过滤（含图片）/排序/分页、实时预览插槽（image/gif 用 `<img>`）与悬停暂停、属性控件与壁纸重命名、快捷控制、设置弹窗（含开机自启动、壁纸帧率上限、壁纸库位置/导入壁纸包文件夹）、Toast |
| `assets/ui/capture.html` | 缩略图抓帧页（`video` 类型包首帧） |
| `assets/ui/video-preview.html` | `video` 类型壁纸的实时预览包装页（`<video muted autoplay loop>`） |
| `assets/ui/app.ico` | 窗口/托盘图标 |
| `assets/default_wallpapers/*` | 内置示例壁纸包（`demo-video` + 11 个支持协议 v2 属性/暂停的动效示例） |
| `src/players/player.h`、`web_player.*`、`video_player.*`、`image/picture_player.*` | 新增 `SetVolume`；WebPlayer 音量脚本 + `volume` 消息；VideoPlayer mpv 音量/静音 IPC、支持 `gif`；PicturePlayer（`image` 类型，IDesktopWallpaper） |
| `src/core/app.cpp`、`src/main.cpp` | `--managed` 受管模式 IPC、运行中切换壁纸/属性覆盖/音量状态、状态事件；受管模式跳过核心热键 |

## 9. 验证记录（2026-12-17，本机 26H2，2560×1600@200%）

| 验收项 | 结果 | 证据 |
|---|---|---|
| 合并启动（只启动 MSLiveWallpaper.exe） | ✅ | UI 日志“核心服务已启动：pid=…”；核心日志加载 `demo-video`/上次应用的 `neon-clock` 并挂载桌面；任务管理器同时存在 `MSLiveWallpaper.exe` 与子进程 `LiveWallpaper.exe`；Win+D 截图为水母视频壁纸（核心渲染） |
| 关闭 UI 到托盘保持桌面壁纸 | ✅ | `WM_CLOSE` 后窗口隐藏、核心进程仍在、Win+D 桌面壁纸继续播放；托盘 `NIN_SELECT` 恢复界面 |
| 「应用」切换到 Web 壁纸（桌面真实生效） | ✅ | UI 选中霓虹时钟 → 应用 → 核心日志 `IPC：切换壁纸 → …\neon-clock`、重建挂载、WebView2 导航成功；底栏标题/状态与卡片 ◉ 更新，桌面实际显示霓虹时钟 |
| 「应用」切换视频壁纸（mpv） | ✅ | 附加库 `mpv-test`（type=video）→ 应用 → 核心日志 `VideoPlayer 启动`、`mpv 启动`（含 `--mute=no --volume=80`、`--wid=…`）、`视频输出就绪`、`播放器内容已生效`；存在 `mpv.exe` 子进程 |
| 真实壁纸暂停/恢复 | ✅ | 底栏暂停按钮 → UI `暂停状态：paused=true` → 核心 `IPC：设置用户暂停`、`PauseState paused=true reasons=[user]`、WebPlayer 广播/`mpv 回传 pause=true`；`Ctrl+Alt+P` 热键 → `paused=false` 恢复（同时验证全局热键由 UI 注册并经 IPC 生效） |
| 音量/静音下发 | ✅ | 音量滑块点击 → UI `音量调整：80%` → 核心 `WebPlayer 音量设置 volume=80 muted=false`（通知 1 个就绪页面）或 `VideoPlayer 音量设置 volume=80 muted=false`；mpv 命令行含 `--volume=80 --mute=no` |
| 属性实时同步到预览动图 + 真实壁纸 | ✅ | 霓虹时钟取消「显示秒」：右侧预览与底部预览立即变为 `HH:MM`，核心日志 `属性更新（IPC）：neon-clock.showSeconds=false` → `宿主事件：display=0 properties(…)`（真实页面收到）；海洋波浪拖拽「波浪层数」5→3：两侧预览波浪层数同步减少，核心日志 `ocean-waves.layers=3` 并广播 properties |
| 实时预览（右侧 + 底部放大） | ✅ | 未选中时右侧占位；选中任意壁纸后右侧 iframe 实时运行（时钟走秒、海浪动画、视频播放）；底部“当前壁纸”放大到 188×106 显示当前壁纸实时动图（视频/时钟/海浪均可见） |
| 悬停播放/暂停按钮 + 暂停隔离 | ✅ | 鼠标移到右侧预览出现暂停按钮（提示“暂停预览”），点击后预览冻结并显示“已暂停”标签 + 播放按钮，底部预览与桌面壁纸继续运行；底部预览同样支持悬停按钮暂停（冻结在 19:22:29，界面状态仍“播放中”），点击预览按钮不影响核心日志（无暂停聚合/state 日志）；真实壁纸暂停时预览仍继续走秒 |
| 视频类型壁纸实时预览 | ✅ | 选中 `mpv-test`：右侧 iframe 加载 `video-preview.html?src=https://pkg-…/video.mp4` 并显示水母视频动图（修复了包装页文件名 `video-preview.html` 与引用不一致的问题） |
| 核心崩溃自动重启 | ✅ | 强制结束 `LiveWallpaper.exe` → UI 日志 `核心壁纸服务意外退出，600 ms 后自动重启` → 新核心（新 pid）加载当前壁纸、重发属性/音量并重新挂载成功 |
| 开机自启动 | ✅ | 设置弹窗开启后 `HKCU\...\Run` 出现 `MSLiveWallpaper = "…MSLiveWallpaper.exe" --autostart`，界面变“已开启”；关闭后注册表值删除、界面“已关闭”；`--autostart` 启动：窗口 `visible=False`、托盘常驻、核心启动并显示桌面壁纸，托盘事件可正常唤出窗口 |
| 退出流程 | ✅ | 托盘退出 / UI `quit` → UI 日志“核心服务已停止”→ 核心收到 `shutdown` → 卸载 mpv（`quit` 写入、超时强杀兜底）→ 应用退出；`MSLiveWallpaper.exe`、`LiveWallpaper.exe`、`mpv.exe` 全部退出，桌面恢复 |
| 单实例 / 示例页脚本 / 缩略图缓存 | ✅ | 已有实例时 `--autostart` 静默退出、普通启动唤起窗口；11 个示例页脚本 `node --check` 全部通过；缩略图缓存命中 `12/12 已就绪` |
| 窗口尺寸 / 应用内右键菜单（体验修复） | ✅ | 默认窗口逻辑 900×640；全屏截图四周露出其它软件窗口与任务栏、可点击切换；900 宽下三栏/底栏/分页完整显示；背景右键显示“刷新壁纸库/打开设置/隐藏到托盘/退出程序”，卡片右键显示“应用壁纸/取消选择/刷新壁纸库”，“隐藏到托盘”窗口 `visible=False` |
| 多屏 / 其他 | ⏸ 未实测 | 本机单屏；`Ctrl+Alt+M` 被系统占用（1409）；视频音量实际听感未人工确认（mpv 参数与 IPC 日志已确认） |

## 10. 已知限制

> ✅ **已解决：运行后桌面右键/图标点击无响应（2026-12-17）**：根因是 WebView2 composition controller 在浏览器进程创建的顶层全屏 `Chrome_WidgetWin_1` 窗口盖住了桌面命中（并非 UI 窗口尺寸、InputRouter 或 explorer 线程问题）。修复：`WebPlayer` 给该窗口加 `WS_EX_TRANSPARENT` 使鼠标命中穿透到桌面/图标层（不隐藏窗口，DComp 渲染与 InputRouter→SendMouseInput 输入不受影响），并在控制器创建/导航完成/看门狗周期兜底。验证：最小化所有窗口后桌面采样点命中 `SysListView32`、右键弹出 Win11 菜单、图标可选中/双击打开回收站、壁纸正常渲染。

- **音量**：通过 WebPlayer 注入脚本作用于 HTML `<video>/<audio>`，以及 mpv 的 `volume/mute`；WebAudio 合成音、Canvas 视觉不受影响；某些页面若在脚本里反复强制 `muted` 可能覆盖宿主设置。
- **实时预览**：预览 iframe 仅接收协议 v2 `properties` 与预览暂停控制；不投递 `audio/system/key`，不授予麦克风/网络等权限（`audio-bars` 预览展示内置空闲动画，真实桌面壁纸在核心侧仍能拿到真实音频频谱）；需要 `chrome.webview` 的第三方页面若未按协议 v2 处理 `properties`，修改属性不会反映到其画面（与核心行为一致）。
- **预览暂停 / 帧率**：预览 iframe 的 rAF 已限到约 30fps（`kPreviewBridgeScript` 定时器 + vsync 门控，165Hz 屏上约 28fps）；窗口隐藏、最小化或 `--autostart` 隐藏启动（UI `ready` 时宿主补发 `hostVisibility`）时暂停预览动画；通用冻结覆盖 rAF、CSS 动画/过渡、HTML 媒体与 setInterval 回调；依赖 `setTimeout` 链或 Web Worker 的页面可能仍有后台更新。真实桌面壁纸本身也由核心注入脚本限到约 30fps，并在任意可见应用窗口最大化/覆盖整屏/≥85% 屏幕面积时自动暂停（遍历所有顶层窗口，小窗口/任务栏菜单临时盖住大窗口时仍保持暂停）。
- **核心重启**：核心崩溃后 UI 自动拉起并重发当前状态；若核心在启动阶段即持续失败（如图形不可用），按 600ms→5s 退避重试，界面提示错误。
- **设置文件分离**：UI 状态（主题/应用壁纸/音量/属性值/壁纸库）在 `%APPDATA%\MSLiveWallpaper\settings.json`；核心属性持久化仍写 `%APPDATA%\LiveWallpaper\settings.json`（由 UI 下发的值覆盖），两处不做合并。
- **开机自启动**：只写当前用户 HKCU Run；若用户在 Windows 设置/任务管理器中禁用，界面会读取 StartupApproved 反映为“已关闭”；重新开启会清除禁用标记。未做安装器统一管理。
- **导入与静态图片（2026-12-17）**：首批支持 jpg/jpeg/png/bmp/tif/tiff、gif、现有视频格式与 html/htm；`webp/apng/svg` 与 `.zip` 包导入暂不支持（后续再说）。静态图片通过 `IDesktopWallpaper` 修改用户 Windows 壁纸且不自动恢复原壁纸（与 Lively 一致），多显示器目前统一 `SetWallpaper(NULL, …)` 应用于所有屏幕（本机单屏未实测多屏）；HTML 整目录复制在 UI 线程同步执行（确认框会显示文件数/大小，极大目录会等待）；GIF 依赖 mpv；图片/GIF 预览用 `<img>` 不支持悬停暂停。
- **其他**：未实现规则/热键配置界面、zip 导入/导出/收藏、多显示器实测；`assets/prototype/` 原型资源仍未入库；第三方壁纸兼容性未系统测试。
