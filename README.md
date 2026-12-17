# LiveWallpaper

Windows 动态壁纸软件，技术路线为 Win32 原生 + Direct3D 11 + DirectComposition + C++20，目标是低占用、不依赖 Steam、完全本地化。

当前进度：**阶段 A（收口与加固）** —— 桌面挂载层与 DComp 渲染宿主已模块化，接入 CMake 构建与最简日志；画面仍为清屏色演示动画，Phase 1 起接入视频壁纸。

## 构建

依赖：

- Windows 10/11（24H2+ 使用 raised desktop 挂载路径，更早版本走经典 WorkerW 分支）
- Visual Studio 2022 Build Tools（MSVC 14.44+）与 Windows SDK 10.0.26100
- CMake 3.20+ 与 Ninja（VS 自带即可）

```bat
cmd /c build.bat
```

产物位于 `build/bin/LiveWallpaper.exe`。如 VS Build Tools 不在默认位置，可设置环境变量 `LWP_VS_DIR` 指向安装根目录（或依赖 `vswhere` 自动探测）。

## 运行

直接运行 `build/bin/LiveWallpaper.exe`，**不要以管理员身份运行**。

| 热键 | 作用 |
|---|---|
| `Ctrl+Alt+Q` | 退出程序（销毁宿主窗口，桌面恢复原样） |
| `Ctrl+Alt+R` | 强制重新挂载（验证恢复逻辑） |

日志位于 `%LOCALAPPDATA%\LiveWallpaper\logs\app.log`（超过 1 MiB 轮转为 `app.old.log`）。

## 代码结构

```
src\
  common\     日志（log）与后续配置、IPC 协议
  core\       主服务：控制窗口、托盘、自启动、显示器/壁纸管理、规则、看门狗
  host\       桌面挂载层（desktop_layer）+ DComp 渲染宿主（render_host）
  players\    视频(mpv) / Web(webview2) / 场景(自研 d3d11)，Phase 1 起填充
  ui\         设置界面，后续阶段填充
```

详细架构、踩坑记录与路线图见 [HANDOFF.md](HANDOFF.md)。
