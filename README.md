# LiveWallpaper

Windows 动态壁纸软件，技术路线为 Win32 原生 + Direct3D 11 + DirectComposition + C++20，目标是低占用、不依赖 Steam、完全本地化。

当前进度：

- **阶段 A（收口与加固）已完成**：桌面挂载层与 DComp 渲染宿主模块化、CMake + Ninja 构建、最简日志、启动自检/回滚与系统事件恢复。
- **Phase 1 MVP 已跑通**：同进程 WebView2（composition hosting）加载本地 HTML 页面，通过 `<video autoplay loop muted>` 循环播放本地 MP4 视频壁纸；WebView2 不可用或缺少视频时自动回退到演示动画。
- **JS 事件协议 v1 已接入**：页面 `ready` 上报、宿主 `state`（暂停/恢复）下发、JS 执行后回传 `state`、视频 `error` 上报；`Ctrl+Alt+P` 热键可切换暂停/恢复。完整暂停策略与配置界面尚未实现。

## 构建

依赖：

- Windows 10/11（24H2+ 使用 raised desktop 挂载路径，更早版本走经典 WorkerW 分支）
- Visual Studio 2022 Build Tools（MSVC 14.44+）与 Windows SDK 10.0.26100
- CMake 3.20+ 与 Ninja（VS 自带即可）
- WebView2 Runtime（Windows 11 自带；开发机 159.0.4402.55）
- WebView2 SDK 1.0.4402.50：由 `scripts/fetch_webview2.ps1` 下载到 `third_party/webview2`（不入库；`build.bat` 检测缺失时自动下载，可用环境变量 `LWP_HTTP_PROXY` 指定代理）

```bat
cmd /c build.bat
```

产物位于 `build/bin/LiveWallpaper.exe`。如 VS Build Tools 不在默认位置，可设置环境变量 `LWP_VS_DIR` 指向安装根目录（或依赖 `vswhere` 自动探测）。

## 运行

1. 把一个本地视频放到 `assets/wallpapers/demo-video/video.mp4`（建议 H.264 MP4、1080p/4K、可循环；视频文件不入库；构建时会随 `assets/` 复制到 `build/bin/assets/`）。
2. 运行 `build/bin/LiveWallpaper.exe`，**不要以管理员身份运行**。
3. 缺少 `video.mp4` 或 WebView2 不可用时，程序回退到清屏色演示动画。

### 自定义 HTML 壁纸（临时测试方式）

也可以直接指定一个本地 HTML 文件或目录（覆盖默认视频壁纸）：

```bat
build\bin\LiveWallpaper.exe --wallpaper D:\path\to\wallpaper.html
build\bin\LiveWallpaper.exe --wallpaper D:\path\to\wallpaper_dir
```

或设置环境变量 `LWP_WALLPAPER`（命令行优先）。传单个 HTML 文件时，将其所在目录映射到 `https://wallpaper.local/`、入口为该文件；传目录时入口为 `index.html`。

说明：
- 任意自包含 HTML/CSS/JS/Canvas 页面的动画都可以渲染到壁纸；目前**尚未做鼠标输入转发**（壁纸窗口位于桌面图标层下方，页面的 `pointermove` / `click` 等鼠标事件暂不会响应）。
- 页面如需使用宿主事件协议（`ready/state/error`），需自行接入 `window.chrome.webview`（参考 `assets/wallpapers/demo-video/index.html`）；不接入也不影响页面渲染。

| 热键 | 作用 |
|---|---|
| `Ctrl+Alt+Q` | 退出程序（销毁宿主窗口，桌面恢复原样） |
| `Ctrl+Alt+R` | 强制重新挂载（验证恢复逻辑） |
| `Ctrl+Alt+P` | 暂停/恢复视频壁纸（经 JS 事件协议下发 `state` 事件） |

### JS 事件协议 v1（最小可用）

消息均为 JSON 对象，带 `version: 1`；WebView2 的 JS 桥为 `window.chrome.webview`。

| 方向 | 消息 | 含义 |
|---|---|---|
| 宿主 → JS | `{"version":1,"type":"state","paused":true\|false}` | 暂停/恢复视频 |
| JS → 宿主 | `{"version":1,"type":"ready","video":{...}}` | 页面与视频元数据就绪 |
| JS → 宿主 | `{"version":1,"type":"state","paused":true\|false}` | 执行指令后的真实状态 |
| JS → 宿主 | `{"version":1,"type":"error","message":"..."}` | 视频/播放错误 |

宿主在收到 `ready` 后会自动同步当前暂停状态，因此重挂/Explorer 重启后暂停状态不会丢失。协议解析目前是简化实现，扩展事件类型前会替换为正式 JSON 库。

日志位于 `%LOCALAPPDATA%\LiveWallpaper\logs\app.log`（超过 1 MiB 轮转为 `app.old.log`）。

## 代码结构

```
src\
  common\     日志（log）与后续配置、IPC 协议
  core\       主服务：控制窗口、托盘、自启动、显示器/壁纸管理、规则、看门狗
  host\       桌面挂载层（desktop_layer）+ DComp 渲染宿主（render_host）
  players\    web\web_player（WebView2 composition hosting，同进程）；后续 video(mpv) / scene(d3d11)
  ui\         设置界面，后续阶段填充
assets\       壁纸资源（demo-video 的 HTML 页面；本地视频不入库）
scripts\      开发辅助脚本（下载 WebView2 SDK）
```

详细架构、踩坑记录、验证记录与路线图见 [HANDOFF.md](HANDOFF.md)；Phase 1 后续落地顺序（壁纸包/Player 接口/输入/音频/协议/多进程）见 [docs/PHASE1_PLAN.md](docs/PHASE1_PLAN.md)。
