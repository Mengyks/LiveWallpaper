# 动态壁纸项目交接报告（HANDOFF）

> 更新日期：2026-12-17
> 仓库：https://github.com/Mengyks/LiveWallpaper
> 当前阶段：**阶段 A、Phase 1 MVP、Step 1 与 Step 2（InputRouter 鼠标交互转发）已完成** —— `wallpaper.json` 壁纸包 + `Player`/`PlayerRegistry`；`type: web` 走同进程 WebView2 composition hosting，`type: video` 走 mpv 子进程（`--wid` 嵌入、D3D11 硬解、JSON IPC）；`InputRouter` 用 RawInput（`RIDEV_INPUTSINK`）全局捕获鼠标 → 过滤（播放器可交互、未暂停、桌面区域、桌面图标跨进程命中测试）→ 显示器局部坐标 → `Player::OnInput` → WebView2 `SendMouseInput`，移动 16ms 限速；演示动画兜底。下一步按 `docs/PHASE1_PLAN.md` 进入 Step 3（AudioBus/SystemBus/协议 v2/自动暂停）

---

## 1. 项目目标与定位

- 目标：做一个 Windows 动态壁纸软件，替代 Wallpaper Engine 的日常使用场景，重点解决两个痛点：
  1. **性能占用低**（硬件解码、原生渲染、完善的暂停策略）；
  2. **不依赖 Steam**（本地运行、独立分发）。
- 技术路线：Win32 原生 + Direct3D 11 + DirectComposition，C++20。按内容类型拆分播放器：先做视频壁纸，再做 Web 壁纸，最后做自研场景渲染器。
- 长期差异化：原生 D3D11 场景渲染器（着色器 / 粒子 / 音频响应）比 Chromium 类方案轻量；暂停/遮挡/电池策略做细；完全本地化。

---

## 2. 开发环境

| 项目 | 值 |
|---|---|
| 系统 | Windows 11 26H2（24H2+ "raised desktop" 新结构） |
| 显示器 | 开发机单屏 2560×1600 物理像素（200% 缩放；多屏代码已写，本机**无法实测**） |
| 显卡 | 双显卡（AMD 核显 + NVIDIA 独显），目前使用默认适配器 |
| 编译器 | MSVC 14.44（VS 2022 Build Tools）+ Windows SDK 10.0.26100.0 |
| 编辑器 | VS Code + C/C++ 扩展 + CMake Tools |
| 运行时 | Windows 11 自带 WebView2 Runtime（开发机 159.0.4402.55）+ WebView2 SDK 1.0.4402.50（脚本下载，不入库） |

开发约定：**不要以管理员身份运行本程序或编辑器**（标准用户运行；提权进程受 UIPI/完整性级别限制，可能操作不了 Shell 窗口）。

---

## 3. 文件清单与构建方式

```
LiveWallpaper\                   ← 仓库根目录
├─ HANDOFF.md                     ← 本文件
├─ README.md                      ← 项目简介与构建说明
├─ docs\PHASE1_PLAN.md            ← Phase 1 后续落地顺序（接口/输入/音频/协议/多进程）
├─ CMakeLists.txt                 ← CMake 构建定义（C++20，WIN32 可执行文件）
├─ build.bat                      ← 构建脚本（vcvars + CMake/Ninja，Release；自动补 WebView2 SDK 与 mpv）
├─ .gitignore                     ← 忽略构建产物、本机配置、third_party、本地视频
├─ .vscode\
│   ├─ tasks.json                 ← Ctrl+Shift+B 调 build.bat
│   └─ launch.json                ← F5 用 cppvsdbg 调试 build\bin\LiveWallpaper.exe
├─ scripts\
│   ├─ fetch_webview2.ps1         ← 下载 WebView2 SDK（1.0.4402.50）到 third_party\webview2（不入库）
│   └─ fetch_mpv.ps1              ← 下载 mpv Windows 构建（shinchiro）到 third_party\mpv（不入库）
├─ assets\wallpapers\demo-video\
│   ├─ wallpaper.json             ← 默认壁纸包清单（type=web，entry=index.html，requiredFiles=video.mp4）
│   ├─ index.html                 ← 全屏 <video autoplay loop muted> 视频壁纸页（JS 协议 v1）
│   ├─ README.md                  ← 视频素材放置说明
│   └─ video.mp4                  ← 本地测试/用户视频（不入库）
├─ src\
│   ├─ main.cpp                   ← 入口：DPI、COM、日志、调用 core::RunApp
│   ├─ common\log.{h,cpp}         ← 最简文件日志（%LOCALAPPDATA%\LiveWallpaper\logs\app.log）
│   ├─ common\json.{h,cpp}        ← 最小 JSON 解析器（wallpaper.json、mpv IPC 回复）
│   ├─ common\text.h              ← UTF-16 ↔ UTF-8 转换
│   ├─ core\app.{h,cpp}           ← 主服务：控制窗口、热键、定时器、看门狗、事件恢复、播放器编排
│   ├─ core\wallpaper_package.{h,cpp} ← 壁纸包（wallpaper.json）解析/校验/旧 --wallpaper 兼容
│   ├─ host\desktop_layer.{h,cpp} ← 桌面挂载层：结构探测、宿主窗口、z 序看门狗
│   ├─ host\render_host.{h,cpp}   ← DComp 渲染宿主：设备、交换链、visual、叠加层、演示内容显隐
│   ├─ host\input_router.{h,cpp}  ← 鼠标输入路由：RawInput 捕获、桌面/图标/暂停过滤、坐标换算、16ms 限速
│   ├─ players\player.h           ← Player 抽象接口（Start/Attach/DetachAll/SetPaused/HasActiveContent）
│   ├─ players\player_registry.{h,cpp} ← 按包 type 创建播放器（web / video）
│   ├─ players\web\web_player.{h,cpp} ← WebView2 composition hosting 播放器（type: web）
│   ├─ players\video\video_player.{h,cpp} ← mpv 子进程 + JSON IPC 播放器（type: video）
│   └─ ui\ (空，后续阶段)         ← 设置界面
├─ Win32Study\
│   ├─ Module1\main.cpp           ← 学习用：Win32 窗口 + D3D11 清屏动画（保留）
│   └─ Module2\main.cpp           ← Phase 0 单文件原版（已被 src 取代，保留作参考）
├─ third_party\webview2\          ← WebView2 SDK 本地解压目录（已忽略）
├─ third_party\mpv\               ← mpv Windows 构建解压目录（已忽略，由 fetch_mpv.ps1 下载）
└─ build\                         ← 构建目录（已忽略）；产物在 build\bin\LiveWallpaper.exe
```

构建与运行：

- VS Code 打开仓库根目录 → `Ctrl+Shift+B` 构建（调 `build.bat`）→ `F5` 调试 `build\bin\LiveWallpaper.exe`；
- 命令行：`cmd /c build.bat`（默认使用本机 VS Build Tools 路径，可用环境变量 `LWP_VS_DIR` 覆盖；CMake/Ninja 优先用 VS 自带版本）；
- 构建系统：CMake（3.20+）+ Ninja，单配置 Release；新增源文件需加入 `CMakeLists.txt`；
- WebView2 SDK：`build.bat` 检测到 `third_party\webview2` 缺失时会调用 `scripts\fetch_webview2.ps1` 从 NuGet 下载（可用 `LWP_HTTP_PROXY` 指定代理），SDK 目录不入库；
- mpv：`build.bat` 检测到 `third_party\mpv\mpv.exe` 缺失时会调用 `scripts\fetch_mpv.ps1` 下载最新 `mpv-x86_64-*.7z` 并解压（当前开发机为 v0.42.0-269-gafd386480，20261210 构建；解压依赖 Windows 11 自带 `tar.exe` 或 7z；下载失败只告警不阻塞构建）。CMake 的 `copy_mpv` 目标只复制 `mpv.exe` 与 `d3dcompiler_43.dll` 到 `build\bin\mpv\`；运行时可另用环境变量 `LWP_MPV` 覆盖 mpv.exe 路径；
- 视频素材：默认 `demo-video` 包（type=web）需要 `assets\wallpapers\demo-video\video.mp4`（构建时随 `assets/` 复制到 `build\bin\assets\`；不入库）；缺失时清单 `requiredFiles` 校验失败并回退清屏色演示动画；`type: video` 壁纸包由 mpv 播放；
- 运行日志：`%LOCALAPPDATA%\LiveWallpaper\logs\app.log`（UTF-8，超过 1 MiB 轮转为 `app.old.log`）。

全局热键（由 `core\app.cpp` 注册）：

| 热键 | 作用 |
|---|---|
| `Ctrl+Alt+Q` | 退出程序（销毁宿主窗口、结束 mpv 子进程，桌面恢复原样） |
| `Ctrl+Alt+R` | 强制重新挂载（测恢复逻辑，不用重启 explorer） |
| `Ctrl+Alt+P` | 暂停/恢复当前壁纸（Web 壁纸经 JS 协议；mpv 经 IPC） |

---

## 4. 已完成内容

### 4.1 学习里程碑

- **Module1**：Win32 窗口 + 消息循环 + D3D11 设备 / 交换链 / RTV / Clear / Present（清屏颜色循环动画）。

### 4.2 Phase 0 成果（`Win32Study\Module2\main.cpp`）

- 每个显示器一个宿主窗口 + 一个组合交换链（`CreateSwapChainForComposition`）+ 一个 DComp visual，渲染随时间流动的清屏色（多屏时色相错开 60°）。
- 挂载到桌面图标层下方：支持 Win11 24H2+（raised desktop），代码中保留 Win10~23H2 的经典 WorkerW 分支（未实测）。
- 自恢复：隐藏的顶层控制窗口接收 `TaskbarCreated` 广播、`WM_DISPLAYCHANGE`；500ms 看门狗检查挂载有效性；失效则自动重建窗口/重新挂载。
- 退出清理：销毁宿主窗口、释放 D3D11/DComp 对象。

### 4.3 关键发现（踩坑记录，后续必须遵守）

1. **24H2+ 桌面真实结构**：`Progman` 带 `WS_EX_NOREDIRECTIONBITMAP`（没有 GDI 重定向表面）；`SHELLDLL_DefView`（带 `WS_EX_LAYERED`）是 `Progman` 的子窗口，覆盖整屏。
2. **必须给 `Progman` 发 `0x052C` 强制“升起”桌面**：不发时 Shell 没有子 `WorkerW`，`DefView` 是不透明的、自己画系统壁纸，插在它下面的任何窗口都会被完全盖住（实测）；发完后 Shell 创建子 `WorkerW` 画系统壁纸、`DefView` 变透明。正确 z 序（Progman 子窗口，从上到下）：
   ```
   SHELLDLL_DefView  →  我们的宿主窗口  →  WorkerW（Shell 画系统壁纸）
   ```
3. **挂载顺序不能乱**：
   `CreateWindowEx(WS_POPUP)` → 改样式 `WS_CHILD`（去掉 `WS_POPUP`）→ 加 `WS_EX_LAYERED | WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW` → `SetLayeredWindowAttributes(hwnd, 0, 255, LWA_ALPHA)` → **然后** `SetParent(hwnd, progman)` → `SetWindowPos(hwnd, defView, ...)` 插到 DefView 正下方 → 把 WorkerW 压到 `HWND_BOTTOM`。
   `WS_EX_LAYERED` 必须在 `SetParent` 之前设置，顺序反了会被静默忽略。
4. **画面必须走 DirectComposition + flip 模型的组合交换链**：
   `DXGI_SWAP_CHAIN_DESC1`：`B8G8R8A8_UNORM`、`FLIP_SEQUENTIAL`、`BufferCount=2`、`SampleDesc.Count=1`、`AlphaMode=PREMULTIPLIED`。GDI / OpenGL / 老式 blt 交换链在 raised 结构下不会被合成（实测 DComp 方案在 DefView 下工作正常）。
5. **DComp 对象要基于同一个 D3D11 设备**：`D3D11CreateDevice`（带 `D3D11_CREATE_DEVICE_BGRA_SUPPORT`）→ `IDXGIDevice` → `GetAdapter` → `GetParent(IDXGIFactory2)` → `DCompositionCreateDevice(dxgiDevice)` → `CreateTargetForHwnd(hwnd, TRUE)` / `CreateVisual` / `SetContent(swapChain)` / `SetRoot` / `Commit`。visual 树不变时 `Commit` 只需一次。
6. **换系统壁纸 / 幻灯片 / 虚拟桌面切换**会让 Shell 销毁或重建 `WorkerW`（甚至让桌面短暂退出 raised 状态）→ 看门狗每 500ms 调 `EnsureDesktopZOrder()`：顺序不对就重排；WorkerW 丢失就重发 `0x052C`。
7. **资源管理器重启**：`Progman/DefView/WorkerW` 全部换新，我们的子窗口会被系统连带销毁；宿主窗口的 `WM_DESTROY` 只清理该槽位资源、**不退出程序**；`TaskbarCreated` 广播 + 看门狗触发重建。实测 explorer 自动重启约 250ms，~3s 内壁纸恢复。
8. **DPI**：入口调用 `SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2)`，所有尺寸按物理像素；DComp 不做 DPI 缩放，**不要**做 `96/DPI` 反向补偿。
9. **不要提权**：以当前标准用户运行；提权进程受 UIPI/完整性级别限制，可能找不到或操作不了 Shell 窗口。
10. **`TaskbarCreated` 只有顶层窗口收得到**：控制窗口必须是顶层窗口（不能用 `HWND_MESSAGE` 消息窗口）。
11. `BitBlt` 类抓屏抓不到 DComp 内容；验证要看屏幕截图（DWM 合成结果）。
12. 经典路径 `0x052C`：发完后找“挂着 DefView 的顶层窗口之后的第一个顶层 WorkerW”，`SetParent` 到它。本机不适用，仅作回退。

### 4.4 验证记录（2026-12-17，本机 26H2）

| 验收项 | 结果 | 证据 |
|---|---|---|
| 图标下可见 | ✅ 通过 | z 序 `DefView → LWPHostWindow → WorkerW`；Win+D 截图确认桌面图标下是我们的动画色，中心像素 1.4s 内变化（如 `254,79,49 → 189,0,193`） |
| Win+D 不消失 | ✅ 通过 | 切到桌面状态宿主窗口 `IsWindowVisible=True`，颜色持续流动；切回窗口后仍正常 |
| 资源管理器重启恢复 | ✅ 通过 | 杀 explorer 后自动重建：新 Progman 下出现新 `LWPHostWindow`，z 序正确；Win+D 截图颜色正常变化 |
| 多屏 | ⚠️ 未实测 | 本机只有 1 块屏。代码用 `EnumDisplayMonitors` 每屏一个窗口/交换链/visual，坐标按父窗口客户区换算，色相错开 60°；接外接屏再验 |
| 经典路径（≤23H2） | ⚠️ 未实测 | 按资料实现（`0x052C` + 顶层 WorkerW），无对应系统验证 |

测试结束后已清理测试进程与临时截图，Progman 下只剩 `DefView + WorkerW`，桌面恢复系统壁纸。

### 4.5 阶段 A：收口与加固（已完成）

- **模块化**：Module2 单文件拆为 `src\` 模块（见第 3 节）：
  - `common\log`：线程安全的最简文件日志（UTF-8、毫秒时间戳、1 MiB 轮转）；
  - `host\desktop_layer`：`DesktopLayer` 封装桌面结构探测、宿主窗口创建/挂载/回滚、z 序看门狗、有效性检查；宿主窗口被外部销毁（如 Explorer 重启）时回调通知上层；
  - `host\render_host`：`RenderHost` 封装 D3D11/DXGI/DComp 设备初始化、每屏组合交换链与 visual 绑定、每帧渲染；`Present` 返回 `DXGI_ERROR_DEVICE_REMOVED/RESET` 时标记设备丢失；
  - `core\app`：`App` 管理控制窗口、热键、渲染/看门狗定时器、桌面重建流程、会话/电源事件恢复与图形设备丢失重建；
  - `main.cpp`：只做 DPI、COM、日志初始化并调用 `core::RunApp`。
- **构建**：引入 CMake（C++20、`/W4`、`/utf-8`）+ Ninja；`build.bat` 自动调用 `vcvars64.bat` 并补上 VS 自带 CMake/Ninja 路径；产物 `build\bin\LiveWallpaper.exe`。
- **日志**：关键路径均有 INFO/WARN/ERROR 记录（启动、挂载结果与显示器矩形、z 序修复、外部销毁、重建、设备丢失、退出）；重试类日志做了一次性节流，避免看门狗刷屏。
- **启动自检/回退（失败不弄坏桌面）**：
  - 图形初始化失败直接报错退出，不触碰桌面；
  - `DesktopLayer::Setup` 任一显示器失败则 `Teardown` 完整回滚；`RenderHost::BindAll` 失败则回滚已创建资源并卸下窗口；
  - 启动挂载失败（Shell 未就绪）不退出，看门狗每 500ms 重试；首次挂载后执行自检并写日志。
- **系统事件恢复**：
  - 原有：`TaskbarCreated`、`WM_DISPLAYCHANGE`、500ms 看门狗（有效性 + z 序）、`Ctrl+Alt+R`；
  - 新增：`WM_POWERBROADCAST`（睡眠/休眠恢复）、`WM_WTSSESSION_CHANGE`（锁屏日志、解锁/控制台连接后检查并修复挂载）；`WTSRegisterSessionNotification` 失败仅告警；
  - 图形设备丢失（`Present` 检测）→ 释放桌面挂载与设备 → 重建 D3D11/DComp 设备并重新挂载，失败时按看门狗节流重试。

### 4.6 阶段 A 验证记录（2026-12-17，本机 26H2）

| 验收项 | 结果 | 证据 |
|---|---|---|
| CMake + Ninja 构建 | ✅ 通过 | `build.bat` 生成 `build\bin\LiveWallpaper.exe`，`/W4` 无警告 |
| 日志与启动自检 | ✅ 通过 | `app.log` 记录启动、图形初始化、挂载（1 台显示器 2560×1600、raised）、启动自检通过 |
| 桌面挂载与 z 序 | ✅ 通过 | Progman 子窗口顺序 `SHELLDLL_DefView → LWPHostWindow → WorkerW`；宿主窗口 visible，ex 含 LAYERED/NOACTIVATE/TOOLWINDOW |
| 图标下可见 + 动画 | ✅ 通过 | 切换桌面后 2560×1600 截图中心区域均值 1.5s 内 `58,70,255 → 10,229,144`；重建后再次采样 `5,221,156 → 146,227,9` |
| 强制重挂 | ✅ 通过 | 向控制窗口投递 `WM_HOTKEY(id=2)` 后日志记录重建成功、z 序保持正确（本机 `RegisterHotKey` 返回 1409 热键被占用，见第 5 节） |
| Explorer 重启恢复 | ✅ 通过 | 杀掉 explorer 后应用未退出；日志先“桌面挂载失败…持续重试”，约 1.3s 后在新 Progman 上重建成功；随后收到 `TaskbarCreated` 校验仍有效 |
| 更换系统壁纸 | ✅ 通过 | `SPI_SETDESKWALLPAPER` 重设当前壁纸后 Shell 重建 WorkerW，看门狗记录“桌面 z 序异常”并自动重新插入到 DefView 下方，z 序恢复 |
| 睡眠恢复/解锁/显示变化消息 | ✅ 逻辑通过（模拟） | 投递 `WM_POWERBROADCAST(0x12)`、`WM_WTSSESSION_CHANGE(0x8)`、`WM_DISPLAYCHANGE` 分别触发检查/重建日志；真实锁屏解锁、睡眠唤醒、切分辨率未人工实测 |
| 优雅退出 | ✅ 通过 | `WM_CLOSE` 后日志“开始退出/应用退出”，进程退出，Progman 下只剩 `SHELLDLL_DefView + WorkerW`，宿主窗口已销毁 |
| 多屏 | ⏸ 暂缓 | 本机受硬件限制无法验收（按约定先跳过，代码保留每屏独立槽位） |
| 经典路径（≤23H2） | ⚠️ 未实测 | 同 Phase 0 |

### 4.7 Phase 1 MVP：WebView2 视频壁纸（2026-12-17 完成）

- **可行性 spike 结论**：WebView2 的 composition hosting 与当前 24H2+ raised desktop + DComp 宿主兼容。
  - 验证路径：`DesktopLayer` 宿主窗口 → `RenderHost` 的 DComp target/root visual（演示动画内容）→ 子 overlay visual → `ICoreWebView2Environment3::CreateCoreWebView2CompositionController(hostHwnd)` → `ICoreWebView2CompositionController::put_RootVisualTarget(overlay)` → `dcomp->Commit()` → `put_Bounds(显示器物理像素)` → `put_IsVisible(TRUE)`。
  - 结论：图标签名下方可见、JS 动画运行、鼠标/层级正常；无需使用 windowed controller 方案。
- **实现**：
  - `src/players/web/web_player.{h,cpp}`：同进程 WebView2 播放器。异步创建环境（用户数据目录 `%LOCALAPPDATA%\LiveWallpaper\WebView2`），按 `displayIndex` 管理 composition controller；设置 RootVisualTarget + Commit + Bounds/Visible；通过 `SetVirtualHostNameToFolderMapping(L"wallpaper.local", 资源目录)` 加载 `https://wallpaper.local/index.html`；监听 `NavigationCompleted`（成功后置 active）与 `ProcessFailed`（回退演示动画）；支持 `DetachAll`/`Close` 以配合宿主重建与退出。
  - `RenderHost`：新增 `CreateOverlayVisual(index)`（在演示 visual 之上创建子 visual）与 `DCompDevice()`；演示交换链保留作为兜底。
  - `App`：启动时检查 `assets\wallpapers\demo-video\index.html` 与 `video.mp4` 均存在才启动 WebView2，否则保持演示动画；挂载后为每台显示器创建 overlay visual 并 `Attach`；重挂/Explorer 重启/退出时 `DetachAll` 并释放；页面加载成功且 active 时跳过底层演示动画的 Present，失败/进程异常时自动恢复演示动画。
  - `assets\wallpapers\demo-video\index.html`：全屏 `<video autoplay loop muted playsinline>` + `object-fit: cover`；按当前阶段要求**未加入 JS 事件逻辑**。
  - `scripts\fetch_webview2.ps1` + `build.bat` 自动下载 WebView2 SDK；`third_party/` 与本地 `*.mp4` 已加入 `.gitignore`。
- **视频素材**：本地测试使用 1080p H.264 样本（10s/1MB 水母）；用户实际壁纸视频放入 `assets\wallpapers\demo-video\video.mp4` 即可（不入库）。H.264 已验证，HEVC 等格式依赖系统/Edge 解码支持。

### 4.8 Phase 1 MVP 验证记录（2026-12-17，本机 26H2）

| 验收项 | 结果 | 证据 |
|---|---|---|
| WebView2 环境与导航 | ✅ 通过 | 日志：环境就绪 → 事件注册 → 发起导航 → `页面加载完成 display=0 isSuccess=true`（首次约 2.1s） |
| 图标下视频播放 | ✅ 通过 | Win+D 截图确认桌面图标下方显示水母视频；间隔 1.2s 两帧采样像素变化（视频在播放），非演示色 |
| 强制重挂 | ✅ 通过 | `WM_HOTKEY(id=2)` 后日志重建成功、WebView2 重新绑定并导航成功（约 2s），z 序正确 |
| Explorer 重启恢复 | ✅ 通过 | 杀 explorer 后看门狗重建，WebView2 重新绑定并加载成功；Win+D 截图正常显示视频，z 序 `DefView → LWPHostWindow → WorkerW` |
| 优雅退出 | ✅ 通过 | `WM_CLOSE` 后日志“开始退出/应用退出”，进程退出，对应 WebView2 子进程全部退出，Progman 只剩 `DefView + WorkerW` |
| 性能基线（1080p H.264，2560×1600@200%，3s 采样） | 📊 记录 | 总 working set ≈ 744MB（LiveWallpaper 179MB + WebView2 子进程约 565MB）；CPU ≈ 15% 单核（0.94% 全 16 核）；GPU ≈ 19% 合计（`videodecode` 6.2%、3D 8.6% + 4.2%，硬解已生效） |
| 多屏 | ⏸ 暂缓 | 同前，按 displayIndex 设计但本机无第二屏 |
| 无视频兜底 | ✅ 通过（无视频） | 临时移走 `video.mp4` 启动：日志“未找到视频壁纸资源…使用演示动画兜底”，挂载成功并运行演示动画；WebView2 环境创建失败路径仅代码检查未实测 |

### 4.9 JS 事件协议 v1（2026-12-17 完成）

- **协议**（JSON 对象，带 `version: 1`；WebView2 JS 桥 `window.chrome.webview`）：
  - 宿主 → JS（`ICoreWebView2::PostWebMessageAsJson`）：
    - `{"version":1,"type":"state","paused":true|false}`：暂停/恢复视频
  - JS → 宿主（`chrome.webview.postMessage` → `add_WebMessageReceived` / `get_WebMessageAsJson`）：
    - `{"version":1,"type":"ready","video":{"width":..,"height":..,"duration":..,"paused":..}}`：页面 + 视频元数据就绪
    - `{"version":1,"type":"state","paused":true|false}`：执行指令后的真实状态回传
    - `{"version":1,"type":"error","message":"..."}`：视频加载/播放错误
- **实现**：
  - `assets\wallpapers\demo-video\index.html`：末尾 `<script>` 注册 `chrome.webview.addEventListener('message')`；视频 `loadedmetadata`（或已加载时立即）发送 `ready`；收到宿主 `state` 后调用 `video.pause()/play()` 并回传实际 `paused`；视频 `error` 上报错误码。
  - `WebPlayer`：`OnControllerCreated` 中注册 `add_WebMessageReceived`（令牌保存在 `DisplayEntry.webMessageToken`，`CloseEntry` 时移除）；`OnWebMessage` 解析 `type` 分发 `ready/state/error`；收到 `ready` 后标记 `entry.ready` 并调用 `SendStateTo` 同步当前 `paused_`；新增 `SetPaused(paused, reason)` 向所有 ready 页面广播 `state`；`paused_` 跨重建保留，新页面 `ready` 时自动同步。
  - `core\app.cpp`：新增调试热键 `Ctrl+Alt+P`（`kHotkeyTogglePause`）切换 `WebPlayer::SetPaused`，用于无需 UI 即可验证宿主→JS→宿主事件闭环。
  - 宿主侧 JSON 解析是简化字符串字段提取（`ExtractJsonStringField`，仅支持扁平 `"key":"value"`），等协议复杂化后替换为正式 JSON 库。
- **验证记录**：
  - 握手：日志 `JS 事件：display=0 ready（{"version":1,"type":"ready","video":{"width":1920,"height":1080,"duration":10.01001,"paused":true}}）` → `宿主事件：display=0 state paused=false` → `JS 事件：display=0 state（{"version":1,"type":"state","paused":false}）`。
  - 暂停/恢复：向控制窗口投递 `WM_HOTKEY(id=3)` 后日志完整记录 `收到暂停/恢复热键 Ctrl+Alt+P` → 宿主 `state paused=true` → JS 回传 `state paused=true`；桌面采样区域 1 秒间隔不同像素点数：播放中 480 → 暂停后 **0** → 恢复后 477，证明 JS 正确响应暂停/播放指令。
  - 重挂状态同步：暂停状态下触发 `Ctrl+Alt+R` 重建，新页面 `ready` 报告 `video.paused=true`，宿主立即下发 `state paused=true`，JS 回传 `state paused=true`，暂停状态保持。
  - 热键注册：本机本次运行 `Ctrl+Alt+R/P` 注册成功；`Ctrl+Alt+Q` 仍被外部程序占用（1409）。

### 4.10 自定义 HTML 壁纸加载（2026-12-17 完成）

- **实现**：
  - `WebPlayer::Start(assetDir, entryPage = L"index.html")`：assetDir 映射为虚拟主机根；入口 HTML 相对路径可指定；导航 URL 对非 ASCII/特殊字符做 UTF-8 百分号编码（`EncodeUrlPath`）。
  - `App::StartWebPlayer`：新增壁纸路径覆盖，优先级：命令行 `--wallpaper <path>` / `--wallpaper=<path>` > 环境变量 `LWP_WALLPAPER` > 默认 `assets\wallpapers\demo-video`。path 可为单个 HTML 文件（映射其父目录，入口为该文件名）或目录（入口为 `index.html`）；未指定时保持原默认视频壁纸逻辑（要求 index.html + video.mp4）。
  - 自定义页面不要求包含 JS 事件桥：渲染与 `HasActiveContent()` 仅依赖 `NavigationCompleted` 成功；若页面自带 `chrome.webview` 桥则协议 v1 事件照常工作。
  - `.gitignore` 新增 `/test_resource/`，用户本地测试页面不入库。
- **验证记录**：
  - 使用 `test_resource\black-hole.html`（自包含 Canvas 2D 动画页面）启动：日志 `WebView2 壁纸播放器启动中（目录：...\test_resource，入口：black-hole.html）` → `WebView2 发起导航：... url=https://wallpaper.local/black-hole.html` → `页面加载完成 isSuccess=true`。
  - Win+D 截图确认：黑洞页面（Canvas 动画、文字/控制面板）在桌面图标下方完整显示。
  - 该页面没有内置宿主事件桥，所以不会输出 `JS 事件 ready/state` 日志（正常）；页面的 `pointermove` 光斑与按钮 `click` 因无鼠标输入转发暂不响应（见第 5 节）。

### 4.11 Step 1：壁纸包 + Player 抽象 + mpv 视频播放器（2026-12-17 完成）

- **Step 1a：壁纸包 + Player 抽象**
  - `src/core/wallpaper_package.{h,cpp}`：`WallpaperPackage` 结构与 `LoadWallpaperPackage()`：
    - 解析 `wallpaper.json` 并校验：`version=1`、`id`、`title`（缺省用 id）、`type`、`entry`、`thumbnail`、`requiredFiles`、`permissions`（白名单 `pointer/keyboard/microphone/network/system-audio`，默认全部拒绝，未知权限判错）、`properties`（仅校验为对象，Step 3 使用）、`arguments`（`loop`/`muted`/`hwdec`/`mpvArgs`，未知键告警忽略）；
    - 路径安全：`entry`/`thumbnail`/`requiredFiles` 必须为包内相对路径（拒绝绝对路径、盘符、`..`、NUL）；入口文件与必需文件必须存在；
    - 兼容旧用法（无 `wallpaper.json`）：单 HTML 文件 → 推断 web 包；单视频文件（`.mp4/.webm/.mkv/.mov/.m4v/.avi`）→ 推断 video 包；含 `index.html` 的目录 → 推断 web 包；
    - 覆盖路径解析 `GetWallpaperOverridePath()`：命令行 `--wallpaper <path>`/`--wallpaper=<path>` > 环境变量 `LWP_WALLPAPER` > 默认 `<exe目录>\assets\wallpapers\demo-video`。
  - `src/common/json.{h,cpp}`：自研最小递归下降 JSON 解析器（对象/数组/字符串转义与代理对/严格数字/UTF-8 BOM/嵌套深度 64 限制），同时供 `wallpaper.json` 与 mpv IPC 回复解析使用；`src/common/text.h` 提供 UTF-16 ↔ UTF-8 转换。
  - `src/players/player.h`：`Player` 抽象接口（`Type/Start/Attach/DetachAll/Shutdown/SetPaused/IsPaused/HasActiveContent`，并预留 `OnInput(const InputEvent&)` 给 Step 2）、`DisplayTarget`（显示器下标/宿主窗口/显示器矩形/overlay visual/DComp 设备）、`InputEvent`。
  - `src/players/player_registry.{h,cpp}`：按 `package.type` 创建播放器（`web` → `WebPlayer`，`video` → `VideoPlayer`；未知类型返回 nullptr 并写告警）。
  - `WebPlayer` 收编为 `Player` 的 `"web"` 实现（`Start(package)` 用包根目录与入口；`Attach(DisplayTarget)`）；`assets/wallpapers/demo-video/wallpaper.json` 已添加（`type: web`，`entry: index.html`，`requiredFiles: ["video.mp4"]`）。
  - `core/app.cpp`：`StartWebPlayer` 改为 `StartPlayer`（解析壁纸包 → 日志摘要（id/title/type/entry/root/permissions）→ Registry 创建 → `Start`，任一步失败写明确原因并回退演示动画）；`RebuildDesktop` 组装 `DisplayTarget` 调 `player_->Attach`；`TeardownDesktop`/`OnHostWindowDestroyed`/暂停热键统一走 `Player` 接口；`player_` 是 `unique_ptr<Player>`。
- **Step 1b：VideoPlayer（mpv 子进程）**
  - `src/players/video/video_player.{h,cpp}`：每台显示器启动一个 mpv 进程，命令行：`--no-config --load-scripts=no --terminal=no --vo=gpu --gpu-context=d3d11 --hwdec=<arguments.hwdec> --loop-file=inf --mute=yes --osd-level=0 --osc=no --no-input-default-bindings --no-input-terminal --no-border --panscan=1.0 --wid=0x<宿主HWND> --input-ipc-server=\\.\pipe\LiveWallpaper-mpv-<pid>-<显示器>-<序号> [--pause=yes] -- <视频绝对路径>`；额外参数来自 `arguments.mpvArgs`。
  - IPC：命名管道客户端，**`FILE_FLAG_OVERLAPPED` 异步读写**（避坑见下）；读取线程等待 mpv 创建管道（最多 5s，可被停止事件唤醒）→ 连接 → `observe_property` `vo-configured` / `pause` / `core-idle` 并同步当前暂停状态 → 逐行解析事件（复用 `common/json`）：`vo-configured=true` 置 `active`；`end-file reason=error` 或管道断开置 `active=false` 并回退演示动画。UI 线程写命令用共享状态互斥锁 + 独立写完成事件，最多等 500ms，不会阻塞 UI。
  - 生命周期：`CloseEntry` 先写 `quit` → 置停止事件 → 等进程最多 300ms → 超时 `TerminateProcess`（再等 2s）→ `CancelSynchronousIo` + join 读取线程；作业对象（`JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE`）保证主进程异常退出时系统结束全部 mpv 子进程；管道名含递增序号防重挂撞名；`paused_` 跨重挂保留（重建时新进程带 `--pause=yes`，IPC 连上后再同步一次）。
  - mpv 查找顺序：`LWP_MPV`（exe 或目录）→ `<exe目录>\mpv\mpv.exe` → `<exe目录>\mpv.exe` → `<exe目录>\..\..\third_party\mpv\mpv.exe`；`scripts/fetch_mpv.ps1` 下载 `shinchiro/mpv-winbuild-cmake` 最新 `mpv-x86_64-*.7z` 到 `third_party/mpv`（当前 v0.42.0-269-gafd386480）；`CMakeLists.txt` 的 `copy_mpv` 复制 `mpv.exe` + `d3dcompiler_43.dll` 到 `build\bin\mpv\`。
  - **渲染配合**：`RenderHost` 新增 `DemoContentEnabled()/SetDemoContentEnabled(bool)`（根 visual `SetContent(swapChain/nullptr)` + `Commit`，子 overlay visual 不受影响）；`App::OnRenderTimer` 在 `player_->HasActiveContent()` 为真时隐藏演示内容并停止 Present，失效时恢复演示 visual 并继续画兜底动画。mpv 的 `--wid` 会在宿主窗口内创建子 HWND，清空根 visual 的演示内容后画面即可露出（实测截图确认）。`--panscan=1.0` 等比铺满并裁切，相当于视频版 `object-fit: cover`。
- **踩坑记录（Step 1）**
  1. **同步命名管道句柄的读写会互相串行**：最初管道以同步句柄打开，读线程阻塞在 `ReadFile` 时，UI 线程写 `quit`/`pause` 的 `WriteFile` 被卡住 4–6 秒（导致退出/暂停卡顿）。改用 `FILE_FLAG_OVERLAPPED` + `OVERLAPPED` 事件（读等待同时监听数据事件与停止事件；写等待 500ms 超时后用 `CancelIoEx` 取消并等完成）后，退出耗时降到约 250ms。
  2. **`--wid` 子窗口被 DComp 演示 visual 盖住**：DComp target 为 topmost，演示交换链画面会盖住 mpv 子窗口；必须在播放器 active 时把根 visual 的 `SetContent` 置空（不是隐藏整个 visual，否则子 overlay visual 也被隐藏）。
  3. **`--pause=yes` 启动时 `vo-configured` 仍会变 true**（mpv 会先显示暂停帧），因此暂停状态下重挂/Explorer 恢复后画面仍可见、截图时序不变。
  4. **`--wid` 的 HWND 用 `0x%X` 十六进制传入**可用（本机实测）；mpv 自带 `--panscan=1.0` 实现铺满裁切。
  5. 本机用 `taskkill /F /IM explorer.exe` 后 Explorer 未自动拉起（与早期记录不同），手动 `Start-Process explorer.exe` 后看门狗按预期重建壁纸（旧 mpv 在宿主窗口销毁时退出，`OnHostWindowDestroyed → DetachAll` 清理残留条目）。

### 4.12 Step 1 验证记录（2026-12-17，本机 26H2，单屏 2560×1600@200%）

| 验收项 | 结果 | 证据 |
|---|---|---|
| 默认 `demo-video` 包（web）正常加载 | ✅ 通过 | 日志 `壁纸包已加载（默认壁纸包）：id=demo-video title=演示视频壁纸 type=web entry=index.html root=...\assets\wallpapers\demo-video permissions=[无]` → `web 播放器启动中` → `JS 事件 ready` → `隐藏演示动画 visual`；Win+D 截图视频显示，1s 采样 618/1000 像素变化（avgAbsDiff 112.9） |
| `--wallpaper` 单 HTML（`test_resource\black-hole.html`） | ✅ 通过 | 临时包 `id=black-hole type=web entry=black-hole.html` → 导航 `https://wallpaper.local/black-hole.html` → `isSuccess=true` → 隐藏演示 visual |
| manifest web 包（目录 / `wallpaper.json` 文件） | ✅ 通过 | `test_resource\web-manifest`（`entry: page.html`, `permissions: ["pointer"]`）日志 `permissions=[pointer]`、导航 `page.html` 加载成功；直接传 `wallpaper.json` 路径同样加载成功 |
| 无 manifest 旧目录用法 | ✅ 通过 | `test_resource\web-dir-legacy` 推断为 `type=web entry=index.html` 并加载成功 |
| 校验失败回退（JSON 语法/入口缺失/未知权限/路径不存在/缺必需文件） | ✅ 通过 | 分别日志：`wallpaper.json 解析失败（偏移 82）：JSON 对象的键必须是字符串`、`壁纸入口文件不存在：missing.html`、`permissions 包含未知权限：teleport`、`壁纸包路径不存在`、`壁纸包缺少必需文件：video.mp4`，均回退演示动画且进程不崩溃 |
| `type: video` 包经 mpv 循环播放（`test_resource\mpv-test`，1080p H.264） | ✅ 通过 | 日志 `VideoPlayer 启动`（mpv 路径/参数）→ `mpv 启动`（完整命令行含 `--wid=0x...`）→ `IPC 已连接` → `文件加载完成` → `视频输出就绪` → `隐藏演示动画 visual`；Win+D 截图确认水母视频在桌面图标下铺满显示；1s 采样 626/1000 像素变化（avgAbsDiff 110.8） |
| 视频暂停/恢复（`Ctrl+Alt+P`） | ✅ 通过 | 注入 `WM_HOTKEY(id=3)`：日志 `VideoPlayer 暂停状态：paused=true` + `mpv 回传 pause=true`，1s 截图采样 `changed=0`；再按恢复：`paused=false` + `mpv 回传 pause=false`，`changed=710` |
| 播放中强制重挂（`Ctrl+Alt+R`） | ✅ 通过 | 旧 mpv 约 250ms 内 `quit` 退出，新挂载后新 mpv 启动 + IPC 就绪 + 隐藏演示 visual（等待约 1.5s 后日志 `vo-configured`） |
| 暂停中强制重挂（暂停状态保持） | ✅ 通过 | 新 mpv 命令行含 `--pause=yes`，连上 IPC 后日志 `mpv 回传 pause=true`、`vo-configured` 仍变 true，截图 `changed=0`；恢复后 `changed=710` |
| Explorer 重启恢复 | ✅ 通过 | `taskkill /F explorer.exe`（本机未自动拉起）→ 旧 mpv `end-file reason=quit` + 连接断开 + 恢复演示动画 → 看门狗记录 `桌面挂载失败…重试`；手动启动 explorer 后约 5s 内新挂载 + 新 mpv 输出就绪 + 隐藏演示 visual，随后收到 `TaskbarCreated` 校验挂载有效 |
| mpv 异常退出回退演示动画 | ✅ 通过 | 外部 `taskkill /F mpv.exe` → 日志 `mpv 连接断开…回退演示动画` + `播放器内容不可用，恢复演示动画兜底`；1s 截图采样 `changed=963`（清屏色演示动画） |
| mpv 缺失兜底 | ✅ 通过 | 临时移走 `build\bin\mpv\mpv.exe` 与 `third_party\mpv\mpv.exe`：日志 `未找到 mpv.exe（查找顺序…）` + `video 播放器启动失败` → 演示动画；恢复后正常 |
| 单视频文件 `--wallpaper video.mp4` | ✅ 通过 | 推断临时包 `id=video type=video entry=video.mp4`，mpv 正常播放并隐藏演示 visual |
| 优雅退出与清理 | ✅ 通过 | `WM_CLOSE` → 日志 `请求 mpv 退出（quit 已写入=true）` → `mpv 进程已结束（耗时约 235–250ms）` → `应用退出`；`tasklist` 无残留 LiveWallpaper / mpv，桌面恢复 |
| 多屏 | ⏸ 暂缓 | 本机单屏；VideoPlayer 按 displayIndex 每屏一个 mpv，未实测 |
| 性能基线（同一 1080p H.264 10s 视频，3s 采样） | 📊 记录 | WebView2 `<video>`：总 working set 721MB（主进程 179MB + WebView2 子进程）、CPU 16.4% 单核（1.02% 全 16 核）、GPU 30.0%（3D 23.6% + VideoDecode 6.4%）；mpv：总 working set 404MB（主进程 127MB + mpv 277MB）、CPU 7.3% 单核（0.46% 全 16 核）、GPU 16.0%（Copy 8.9% + VideoDecode 3.9% + 3D 3.2%）。结论：**`type: video` 默认走 mpv**（内存约 -44%、CPU 约 -55%、GPU 约 -47%，硬解均生效）；`type: web` 保留 WebView2（HTML/JS/交互生态），默认 demo-video 仍为 `type: web` 以兼容 JS 协议 v1 演示 |

### 4.13 Step 2：InputRouter 鼠标交互转发（2026-12-17 完成）

- **实现**：
  - 新增 `src/host/input_router.{h,cpp}`（`host::InputRouter`）：
    - **捕获**：控制窗口（隐藏顶层窗口）注册 RawInput 鼠标（`RIDEV_INPUTSINK`），`WM_INPUT` → `GetRawInputData` → `RAWMOUSE`；被动监听全局鼠标，不拦截也不消耗系统输入；`WM_INPUT` 处理后交 `DefWindowProc` 清理。
    - **过滤**：`CheckBasicForwardable` = 播放器存在且 `Player::AcceptsInput()`（WebPlayer=true；VideoPlayer 保持默认 false）+ 未暂停（`Player::IsPaused()`，由 `Ctrl+Alt+P` 切换）+ 光标在显示器矩形内 + `WindowFromPoint` 顶层根窗口为 `Progman`/`WorkerW`（普通应用窗口、任务栏、右键菜单等不转发）；桌面图标用桌面 `SysListView32` 的跨进程 `LVM_HITTEST` 判断（`OpenProcess` + `VirtualAllocEx` + `WriteProcessMemory` + `SendMessageTimeoutW(SMTO_ABORTIFHUNG|SMTO_BLOCK)` + `ReadProcessMemory`），默认图标区域不转发，环境变量 `LWP_INPUT_OVER_ICONS=1` 可临时打开“图标上同时转发”。命中测试失败策略：无法打开 explorer 进程 → 视为未命中并告警一次（不阻塞交互）；调用超时 → 保守按图标处理（不转发）并告警一次。
    - **坐标换算**：显示器矩形 `PtInRect` 匹配（虚拟屏物理坐标，支持副屏负坐标；当前为每显示器一个宿主窗口/播放器条目的 per-monitor 布局），屏幕坐标减去显示器 left/top → 显示器局部物理像素；`InputEvent.displayIndex` 指定目标播放器条目。
    - **限速与顺序**：纯移动只置 `pendingMove_`，由 App 16ms 渲染定时器调用 `Tick()` 在下一拍重新 `GetCursorPos` 后发送（≈60Hz 限速，同时规避下文竞态）；按下/抬起/滚轮立即处理不节流、不丢失，发送前强制冲刷当前位置；同一 RAWMOUSE 包内按 左/右/中 down/up → wheel 顺序转发。
    - **状态日志**：默认仅在“开始向显示器 X 转发鼠标 / 停止转发（原因：…）/ 光标变化”等状态切换各记一条；`LWP_INPUT_LOG=1` 时才逐事件记录（调试）。
    - **生命周期**：`App` 控制窗口创建后 `Start(ctrl_)`、退出 `Stop()`；`StartPlayer` 成功后 `SetPlayer`；`RebuildDesktop` 成功后 `SetMonitors(monitors)`；`TeardownDesktop` / `OnHostWindowDestroyed` 调 `Reset()`（清空 inside/pending/图标命中测试缓存，不向即将卸载的页面发 LEAVE）；`OnRenderTimer` 每 16ms `Tick()`；暂停热键后立即 `Tick()` 使 LEAVE 及时下发。
  - `src/players/player.h`：`InputEvent` 增加 `displayIndex`、`mouseButtons`、`modifiers`（`input_flags::kMouseButtonLeft/Right/Middle`、`kModifierShift/Ctrl/Alt`）；`Player` 新增 `AcceptsInput()`（默认 false，WebPlayer override 为 true）。
  - `src/players/web/web_player.{h,cpp}`：实现 `OnInput`：MOVE / LEFT/RIGHT/MIDDLE DOWN/UP / WHEEL / LEAVE → `ICoreWebView2CompositionController::SendMouseInput`；`virtualKeys` 由鼠标键位与 Shift/Ctrl 构造（WebView2 的 `COREWEBVIEW2_MOUSE_EVENT_VIRTUAL_KEYS` 没有 Alt 位）；`mouseData` 按有符号 32 位传滚轮增量；坐标传显示器局部物理像素（WebView2 按页面 DPR 自动转 CSS 像素，实测 200% 缩放时 clientX = 物理/2）；`LEAVE` 失败不告警（拆控制器瞬间为预期），其他事件失败每条目只记一次；订阅 `CursorChanged` 并尽力 `SetCursor(get_Cursor())`（每条目记一次日志），`CloseEntry` 时移除订阅。
  - `src/core/app.cpp`：`WM_INPUT` 分发到 InputRouter、成员与生命周期接入、暂停热键触发 `Tick`；`CMakeLists.txt` 加入 `src/host/input_router.cpp`。
- **踩坑记录（Step 2）**：
  1. **`WM_INPUT` 到达瞬间 `GetCursorPos` 可能是旧坐标**：合成绝对移动（`mouse_event(MOVE|ABSOLUTE)`）首包实测拿到移动前的位置，页面会收到滞后一拍的 `pointermove`。解决：纯移动不在 `WM_INPUT` 里立即发送，只置 pending，由 `Tick()` 下一拍重新 `GetCursorPos`；按键/滚轮仍立即发送（真实点击时鼠标已停稳）。
  2. **跨进程 `LVM_HITTEST` 的结构体指针必须在 explorer 进程里**：直接把本进程的 `LVHITTESTINFO*` 传给 explorer 会访问非法内存（探针阶段曾导致消息失败/explorer 重启）；必须 `VirtualAllocEx` + `WriteProcessMemory` + `SendMessageTimeoutW` + `ReadProcessMemory`。本 SDK 的 `LVHITTESTINFO` 尾部有扩展字段（不是 16 字节），但 `iItem` 偏移固定为 12（代码用 `static_assert` 校验）。
  3. **桌面图标可能与壁纸页面控件重叠**：本机桌面右侧图标正好压在 `black-hole.html` 控制面板滑块行上；默认策略下这些位置不转发（图标优先），操作被遮挡控件需临时 `LWP_INPUT_OVER_ICONS=1`（此时桌面图标也会同时收到真实鼠标事件，属于该策略的预期语义）。
  4. **RawInput 给的是相对位移 + 按键标志**：屏幕坐标统一用 `GetCursorPos`，不自行累加 `lLastX/lLastY`（避免指针加速/DPI 误差）；桌面命中用 `WindowFromPoint` 而不是渲染目标。

### 4.14 Step 2 验证记录（2026-12-17，本机 26H2，单屏 2560×1600@200%）

| 验收项 | 结果 | 证据 |
|---|---|---|
| 输入链路（`test_resource/input-probe.html` 经 `chrome.webview.postMessage` 回传，日志 `input-debug`） | ✅ 通过 | 移动 (1280,800) → 页面 CSS (640,400)（200% DPR）；点击 (1100,650) → down/up/click button=0；滚轮 +120 → wheel deltaY=-100；拖拽 (800,700)→(1000,750) → down + 10 次 move(buttons=1) + up + click；InputRouter 逐事件日志（`LWP_INPUT_LOG=1`）与页面回传坐标/按键一致 |
| `black-hole.html` 光斑跟随 `pointermove` | ✅ 通过 | 光标分别位于 (900,300) 与 (1700,1100) 时截图采样：光标所在位置比另一张截图亮约 20.2 / 20.6（页面 `spotlight` 径向渐变跟随）；默认日志仅 2 条（开始转发 + CursorChanged） |
| `black-hole.html` 控制面板按钮/滑块 | ✅ 通过 | 点击“引力透镜”开关（2000,1238，空白桌面区）→ 面板 ON→OFF、透镜渲染切换（截图裁剪确认）；`LWP_INPUT_OVER_ICONS=1` 下拖拽“时间倍率”滑块 (2145,1168)→(2280,1168) → 输出 ×1.00→×2.85，日志 `down` → 10×`move(buttons=0x1)` → `up` |
| 普通应用窗口不误触发 | ✅ 通过 | 置顶测试窗口覆盖光标，以及真实 Edge 窗口位于光标下时：日志 `停止向显示器 0 转发鼠标（原因：光标不在桌面区域）`，窗口上的 click 未产生 `input-debug`；窗口/session 恢复后重新移动即恢复转发 |
| 桌面图标冲突策略（默认不转发） | ✅ 通过 | 光标移到图标 (100,220)：日志 `停止向显示器 0 转发鼠标（原因：桌面图标区域）`；点击后壁纸页面无 down/click；截图确认“回收站”已被 Shell 正常选中并显示提示；移回空白桌面恢复转发 |
| 可配置开关 `LWP_INPUT_OVER_ICONS=1` | ✅ 通过 | 启动日志 `InputRouter：RawInput 鼠标已注册（…图标上转发=true…）`；图标区域上的滑块拖拽被转发（同上） |
| 暂停门控（`Ctrl+Alt+P`） | ✅ 通过 | 暂停热键 → 立即日志 `停止向显示器 0 转发鼠标（原因：壁纸已暂停）`（`Tick` 补发 LEAVE）；暂停期间移动/点击无转发、无页面事件；恢复后下次移动日志 `开始向显示器 0 转发鼠标输入` 且页面恢复收到事件 |
| 重挂（`Ctrl+Alt+R`）后输入恢复 | ✅ 通过 | 重挂后页面重新加载完成；移动光标 → `开始向显示器 0 转发鼠标输入` + CursorChanged + 页面收到坐标正确的 move |
| Explorer 重启后输入恢复 | ✅ 通过 | `taskkill /F explorer.exe` + 手动启动 explorer：控制器销毁瞬间 LEAVE 失败不再告警；新挂载/页面加载后切回桌面移动光标 → 转发恢复、页面收到 move |
| 日志不刷屏 | ✅ 通过 | 默认（verbose off）运行 `black-hole.html` 多次移动/点击只产生 2 条 InputRouter 日志；逐事件日志仅在 `LWP_INPUT_LOG=1` 时输出 |
| 光标变化 `CursorChanged` | ⚠️ 部分通过 | 日志确认收到 `WebView2 光标变化：display=0` 且已调用 `SetCursor`；测试期间会话锁屏/桌面切换干扰，未单独肉眼确认光标形状随页面变化（见已知问题） |
| mpv 视频壁纸不接收输入 | ✅ 代码路径确认 | `VideoPlayer` 未 override `AcceptsInput()`（默认 false），InputRouter 基本过滤直接返回，不做命中测试/转发（未在视频包上重复做输入注入） |
| 会话锁定/安全桌面 | ✅ 行为符合预期 | 会话切到锁屏时 `GetCursorPos` 失败、`GetForegroundWindow` 为 0：Tick 记录 `停止向显示器 0 转发鼠标（原因：光标状态无效）` 并停止转发；解锁恢复后继续 |
| 多屏坐标换算 | ⏸ 待实测 | 代码按显示器矩形 `PtInRect` + 局部坐标换算并注释（支持负坐标），本机单屏无法实测 |
| 连续输入 CPU 占用 | 📊 未单独采样 | 设计：移动最多约 60Hz（16ms Tick 冲刷）、图标命中测试随冲刷限频、默认不逐事件写日志；实测多次移动/拖拽无卡顿、日志无刷屏（未记录 CPU% 数值） |

---

## 5. 已知问题 / 待验证清单

- 多显示器（副屏负坐标、不同 DPI、外接屏热插拔）未实测（本机硬件受限，暂缓）。
- 换系统壁纸已实测通过看门狗修复；以下系统场景尚未人工实测：虚拟桌面切换、关闭“显示桌面图标”（Lively 曾遇到挂载失败）、分辨率/缩放变化、真实锁屏/解锁、真实睡眠/唤醒（仅通过消息注入验证了处理逻辑）。
- 本机测试时 `Ctrl+Alt+Q` 的 `RegisterHotKey` 返回 1409（被其他进程占用）；`Ctrl+Alt+R/P` 注册成功。热键逻辑同时通过 `WM_HOTKEY` 注入验证；后续把热键做成可配置或排查占用程序。
- 双显卡（核显 + 独显）适配器选择与功耗未处理，目前用默认适配器。
- 只在 26H2 验证过；24H2 / 25H2 / 23H2 / Win10 未测。
- 兼容性要持续观察：Windows 大版本更新后先用 Spy++ 或现有探测方式核对窗口树（Lively issue #2074 / FeatherWall 文档是可靠信息源）。
- WebView2 内存占用偏高：Step 1 同条件基线 721MB（主进程 179MB + WebView2 子进程）、GPU 30.0%；mpv 同条件 404MB、GPU 16.0%。因此 `type: video` 已默认走 mpv；`type: web` 后续可按需优化（暂停/隐藏 WebView2、限帧/降分辨率）。
- JS 事件协议 v1 已实现 Web 壁纸基础 `ready/state/error` 与暂停/恢复；尚未实现光标/time/音频等更多事件、自动暂停策略（全屏/电池/锁屏；当前靠 `Ctrl+Alt+P` 手动触发），宿主侧 JS 协议解析仍为简化字符串提取（壁纸包与 mpv IPC 已使用 `common/json`）。
- **鼠标交互（Step 2）限制**：坐标换算当前为 per-monitor 布局（每显示器一个宿主窗口/播放器条目），跨屏 span/duplicate 未实现，多屏本机未实测；桌面图标命中测试在无法访问 explorer 进程时退化为“不跳过图标”（告警一次）、`SendMessageTimeout` 超时时保守按图标处理（不转发）；`LWP_INPUT_OVER_ICONS=1` 为临时环境变量开关（设置界面待 Step 5），开启后图标区域会同时转发给壁纸与桌面图标；`pointer` 权限暂未按 manifest 门控（Step 4 权限模型）；`CursorChanged` 的 `SetCursor` 为尽力而为（桌面 Shell 拥有命中窗口），已确认收到事件但光标形状跟随未单独人工确认；mpv 视频壁纸不接收鼠标输入；连续移动下 CPU 未单独采样（16ms 限速 + 默认不逐事件写日志，日志无刷屏）。
- 壁纸入口现支持壁纸包（`wallpaper.json`）与 `--wallpaper`（目录/`wallpaper.json`/单个 HTML/单个视频/旧目录）/ `LWP_WALLPAPER`；尚无设置界面与配置持久化。`permissions` 目前只解析/校验（默认全部拒绝），尚未实际授权任何能力（Step 4 统一权限模型；Step 2 鼠标转发暂未按 `pointer` 权限门控）；`properties` 只校验类型（Step 3）；自定义 HTML 若要用宿主事件协议需页面自行接 `chrome.webview` 桥。
- WebView2 `ProcessFailed` 与 mpv 异常退出/播放错误目前都只回退演示动画，不会自动重建控制器或重启 mpv；windowed hosting 未测试；多屏（每屏一个 WebView2 控制器 / 一个 mpv 进程）/经典路径未实测。
- mpv 相关：只支持 `arguments` 的 `loop`/`muted`/`hwdec`/`mpvArgs`；除 H.264 外的编码（HEVC/AV1 等）与硬件解码组合未实测；`shinchiro` 构建通常为 GPL 许可，闭源分发前需评估或自建 LGPL 构建；`fetch_mpv.ps1` 需联网访问 GitHub（解压依赖 Windows 11 自带 `tar.exe` 或 7z）。
- 本机用 `taskkill /F /IM explorer.exe` 时 Explorer 未自动拉起（手动启动后壁纸正常重建）；`Ctrl+Alt+Q` 仍被外部程序占用（`RegisterHotKey` 返回 1409），`Ctrl+Alt+R/P` 注册成功，热键逻辑同时用 `WM_HOTKEY` 注入验证。
- 暂无配置/单实例/托盘/设置界面；已有模块化工程与日志。

---

## 6. 下一步路线图

### 阶段 A：收口与加固（建议 1–2 天）

- [ ] 接第二块显示器验证多屏（负坐标、不同 DPI、`WM_DISPLAYCHANGE` 热插拔是否重建正确）——**本机硬件受限，暂缓**
- [x] 逐项验收系统事件：换壁纸、Win+D、Explorer 重启已实测通过；睡眠恢复/解锁/显示变化已通过消息注入验证逻辑；虚拟桌面切换、关闭桌面图标、真实锁屏解锁/睡眠唤醒/分辨率变化待人工补测
- [x] `git init` 并对齐 GitHub 远端 `Mengyks/LiveWallpaper`（公开仓库，已完成首次脱敏）
- [x] 把 Module2 的挂载逻辑抽成可复用模块（`src\host\desktop_layer.{h,cpp}` + `render_host.{h,cpp}`），引入 CMake + Ninja 多文件构建
- [x] 加最简日志 + 启动自检/回退（失败时回滚，不破坏桌面）
- [x] 确定目录结构（已按 `src\common|core|host|players|ui` 落地，见第 3 节）

### 阶段 B：Phase 1 — 视频壁纸 MVP（核心可用）

目标：本地视频文件循环播放为桌面壁纸，低占用、能暂停、重启可恢复。

> 当前落地情况（2026-12-17）：MVP 先采用 **WebView2 + HTML `<video>`（同进程 composition hosting）**，已跑通本地 MP4、任意 HTML 页面、JS 事件协议 v1 与宿主重建恢复（见 4.7~4.10）。**Step 1 已完成（见 4.11~4.12）**：壁纸包 `wallpaper.json` + `Player`/`PlayerRegistry` 抽象 + mpv 子进程视频播放器；性能基线（1080p H.264：mpv 404MB/7.3% 单核/GPU 16.0% vs WebView2 721MB/16.4%/30.0%）后确定 `type: video` 默认走 mpv、`type: web` 保留 WebView2，默认 `demo-video` 包仍为 `type: web`。**Step 2 已完成（见 4.13~4.14）**：`InputRouter` 用 RawInput（`RIDEV_INPUTSINK`）全局捕获鼠标 → 过滤（可交互/未暂停/桌面区域/桌面图标默认跳过）→ 显示器局部坐标 → `Player::OnInput` → WebView2 `SendMouseInput`，移动 16ms 限速；`black-hole.html` 光斑/按钮/滑块、普通窗口屏蔽、图标策略、暂停门控、重挂与 Explorer 恢复均实测通过。**后续落地顺序见 [docs/PHASE1_PLAN.md](docs/PHASE1_PLAN.md)：Step 3 AudioBus/SystemBus/协议 v2 → Step 4 键盘/麦克风权限 → Step 5 多进程与 UI**。
>
> 原阶段 B 验收项对应状态：本地视频循环播放 ✅（web `<video>` 与 video mpv 双路径）；暂停/恢复 ✅（`Ctrl+Alt+P`，双后端）；重启/Explorer 恢复 ✅（含 mpv）；交互壁纸鼠标响应 ✅（Step 2，Web 壁纸）；自动暂停策略（全屏/电池/锁屏）与配置/规则 ⏳ 待 Step 3；键盘/麦克风 ⏳ 待 Step 4；多屏 ⏸ 本机硬件受限。

- **视频播放选型**（`type: web` 走 WebView2 + `<video>`；`type: video` 默认走 mpv 子进程；以下为演进方向）：
  1. **libmpv 子进程 + 自有窗口**（低占用/广编码优化后端）：独立进程，mpv 通过 `--wid=<hwnd>` 直接渲染到宿主窗口；IPC 用命名管道或 stdin/stdout JSON；关注参数 `hwdec=auto-safe`、`loop-file=inf`、`vo=gpu`。注意 mpv 官方构建是 GPL，闭源分发需评估或自建 LGPL 构建。
  2. **Media Foundation + `ID3D11VideoProcessor`**（无外部依赖、许可干净）：硬解 → NV12→BGRA blit 到组合交换链后台缓冲（注意 flip-model 后备缓冲不能 `CopyResource`，要走视频处理器 blit）；编解码覆盖依赖系统，工作量大，作为备选。
  3. **WebView2 + HTML `<video>`（当前 MVP）**：HTML/JS 承载内容，视频走 Edge 硬解；优点是统一 Web/视频/交互模型，代价是内存偏高（见 4.8 基线）。
- **进程架构（MVP 就按最终形态搭）**：
  - 主服务进程（隐藏窗口/无窗口）：设置、显示器管理、起停播放器、看门狗、托盘（`Shell_NotifyIcon`）、自启动（HKCU Run）、单实例互斥量；
  - 播放器进程：每个壁纸实例一个进程，握手/状态/错误用 JSON 上报；
  - UI 先简单（配置对话/文件），后续再做独立 UI 进程。
- **性能与暂停策略**：
  - 全屏检测（网格采样窗口覆盖率 + 前台进程名规则，覆盖无边框游戏）+ 暂停；
  - 电池供电 / 远程桌面 / 锁屏 / 屏保时暂停；按应用规则暂停；
  - 暂停实现：停止 Present / 暂停 mpv；进阶：挂起子进程（`DebugActiveProcess`/`NtSuspendProcess`）+ `IDXGIDevice3::Trim` 释放显存；
  - 可选帧率/分辨率上限；同 GPU 多屏共享解码留作优化。
- **配置**：`%APPDATA%\<app>\settings.json` 存壁纸库、每屏壁纸、规则。
- **验收标准**：
  - 1080p/4K H.264/HEVC 视频在图标下循环播放，GPU 有硬解（Video Decode）；
  - 全屏游戏/视频时自动暂停、退出后恢复；电池模式暂停；
  - explorer 重启、换壁纸、多屏热插拔后恢复；
  - 记录待机 CPU/GPU/内存数值作为基线。

### 阶段 C：Phase 2 — Web 壁纸 + 音频响应

- WebView2 播放器进程：`CreateCoreWebView2EnvironmentWithOptions` → `CreateCoreWebView2Controller(hostHwnd)`，宿主挂载同 Module2；注入 JS 桥（属性、播放状态、鼠标位置）；支持 HTML/JS 与 Shadertoy 风格 WebGL 页面。注意后台节流/进程被杀、内存较高（全屏 WebGL 可能数百 MB），提供降分辨率与限帧。
- 音频可视化：WASAPI loopback（`AUDCLNT_STREAMFLAGS_LOOPBACK`）抓系统输出 → 后台线程 1024 点 FFT（自适应增益/节拍检测）→ 推给 Web JS 桥或场景渲染器。
- 验收：Web 壁纸可挂载/暂停/恢复；音频频谱随系统声音变化且 CPU 低。

### 阶段 D：Phase 3 — 原生场景渲染器（差异化）

- 自研 D3D11 渲染器直接画进宿主交换链：全屏三角形 + HLSL 着色器管理、纹理/离屏 RT、图层（图片/视差/粒子/文字）、时间与音频参数、场景描述文件（JSON + 资源目录）。
- 可选：GLSL/Shadertoy 风格着色器支持（SPIRV-Cross 转 HLSL）、简单粒子系统。
- 验收：着色器/粒子/音频响应壁纸稳定运行，占用明显低于 Web 方案。

### 阶段 E：Phase 4 — 打磨与分发

- 壁纸库管理 UI（缩略图缓存、导入/删除）、热键、中文界面；
- 规则界面化（按应用/全屏/电源）、崩溃恢复、日志导出；
- 安装包（Inno Setup 或 MSIX）、便携版、升级策略；
- 性能基线对比（与 Lively 对比），每次大改后跑一遍验收脚本防回退。

---

## 7. 参考文档（精简版，都在本轮验证中用到过）

- 桌面挂载与 DComp：
  - FeatherWall 架构文档（24H2+ 实测最细）：https://github.com/RitvikDayal/featherwall/blob/main/docs/architecture.md
  - jensroth-git《Adapting C++ Live-Wallpaper Apps to Windows 11 24H2》：https://github.com/lively-community/lively/issues/2074#issuecomment-3017842549
  - Lively issue #2074（微软对 raised desktop 的说明）：https://github.com/lively-community/lively/issues/2074
  - Lively `WinDesktopCore.cs`（生产实现）：https://github.com/rocksdanister/lively/blob/9d996c3/src/Lively/Lively/Core/WinDesktopCore.cs
- Direct3D / 合成：
  - DXGI flip model：https://learn.microsoft.com/en-us/windows/win32/direct3ddxgi/for-best-performance--use-dxgi-flip-model
  - Kenny Kerr《High-performance window layering using the Windows Composition Engine》：https://learn.microsoft.com/en-us/archive/msdn-magazine/2014/june/windows-with-c-high-performance-window-layering-using-the-windows-composition-engine
  - `CreateTargetForHwnd`（窗口四层模型）：https://learn.microsoft.com/en-us/windows/win32/api/dcomp/nf-dcomp-idcompositiondevice-createtargetforhwnd
  - `CreateSwapChainForComposition`：https://learn.microsoft.com/en-us/windows/win32/api/dxgi1_2/nf-dxgi1_2-idxgifactory2-createswapchainforcomposition
  - D3D11 最小设备/交换链教程：https://learn.microsoft.com/en-us/windows/win32/direct3d11/overviews-direct3d-11-devices-initialize
- 后续阶段：
  - mpv 手册（`hwdec` / `loop-file` / `vo` / `wid`）：https://mpv.io/manual/master/
  - WebView2 Win32 入门：https://learn.microsoft.com/en-us/microsoft-edge/webview2/get-started/win32
  - WASAPI Loopback Recording：https://learn.microsoft.com/en-us/windows/win32/coreaudio/loopback-recording
  - Lively 性能 Wiki（暂停算法/硬解）：https://github.com/lively-community/lively/wiki/Performance
  - Sucrose Performance Rules：https://github.com/Taiizor/Sucrose/wiki/Performance-Rules
  - MotionWallpaper（MF + D3D11 + DComp 参考）：https://github.com/1114656/MotionWallpaper

---

## 8. 已确定的决策与约定

- 语言：C++20（VS 2022 Build Tools + Windows SDK 10.0.26100），不用 MinGW。
- 渲染/呈现统一走 **DComp + flip 组合交换链**；挂载分支由 `WS_EX_NOREDIRECTIONBITMAP` 特性检测决定（不按 build 号判断）。
- **每显示器一个宿主窗口**（不用单窗口跨虚拟屏），便于不同 DPI / 分辨率 / 壁纸内容。
- **多进程隔离**：核心服务 / UI / 播放器分开（Phase 1 落实）。
- 注释和文档用中文，代码标识符用英文。
- Demo 热键约定：`Ctrl+Alt+Q` 退出、`Ctrl+Alt+R` 重挂、`Ctrl+Alt+P` 暂停/恢复。
- 公开仓库脱敏约定：不提交个人账号、私人邮箱、本机用户目录路径；提交作者使用 GitHub noreply 邮箱；`build/`、`.vs/` 与本机相关配置（`.vscode/c_cpp_properties.json`）不入库。
- 构建：CMake + Ninja（单配置 Release），`build.bat` 为统一入口，产物 `build\bin\LiveWallpaper.exe`。
- 日志：`common\log` 输出到 `%LOCALAPPDATA%\LiveWallpaper\logs\app.log`（UTF-8，1 MiB 轮转），日志不入库。
- **壁纸包格式（Step 1 决定）**：目录 + `wallpaper.json`（version 1：`id`/`title`/`type`/`entry`/`thumbnail`/`requiredFiles`/`permissions`/`properties`/`arguments`）；`type` 决定播放器；入口与必需文件必须是包内相对路径；`permissions` 白名单默认全部拒绝；旧 `--wallpaper` 单 HTML/单视频/旧目录自动推断为临时包。
- **播放器抽象（Step 1 决定）**：`Player` 接口（`Start/Attach/DetachAll/Shutdown/SetPaused/IsPaused/HasActiveContent/OnInput`）+ `PlayerRegistry` 按 `type` 创建（`web` → `WebPlayer`，`video` → `VideoPlayer`）；`App` 不再直接依赖具体播放器；`DisplayTarget` 统一传显示器/宿主窗口/overlay visual/DComp 设备。
- **视频后端（Step 1 决定）**：`type: video` 默认走 mpv 子进程（`--wid=<宿主HWND>` + `vo=gpu`/`gpu-context=d3d11` + `hwdec` + `panscan=1.0` + `loop-file=inf` + IPC 命名管道异步 JSON）；`type: web` 仍走同进程 WebView2 composition hosting（`<video>` 可用）；性能基线 mpv 明显低于 WebView2（见 4.12），默认 `demo-video` 包为 `type: web` 保持协议 v1 演示兼容。
- Phase 1 内容运行时：WebView2 同进程 composition hosting（`ICoreWebView2CompositionController` + `put_RootVisualTarget` 挂到 `RenderHost` 创建的 overlay visual；`put_Bounds` 用物理像素）；mpv 在宿主窗口内创建子窗口并渲染，播放器 active 时由 `RenderHost::SetDemoContentEnabled(false)` 清空演示 visual 内容以露出 mpv 画面。
- 壁纸页面通过虚拟主机 `https://wallpaper.local/` 映射到壁纸包根目录（默认 `assets\wallpapers\demo-video\`）；`<video>` 使用 `autoplay loop muted playsinline` + `object-fit: cover`；mpv 用 `--panscan=1.0` 等价铺满裁切。
- JS 事件协议 v1：`chrome.webview.postMessage` ↔ `PostWebMessageAsJson` 双向 JSON（`ready` / `state` / `error`）；宿主维护 `paused_` 并在页面 `ready` 时同步；`Ctrl+Alt+P` 为调试暂停/恢复热键（VideoPlayer 经 IPC 同步 `paused_`）；后续扩展事件仍走同一通道。宿主侧壁纸包与 mpv IPC 使用自研 `common\json` 解析器。
- WebView2 SDK（1.0.4402.50）、mpv（`third_party\mpv`，当前 v0.42.0-269-gafd386480）与本地视频素材不入库，分别由 `scripts\fetch_webview2.ps1`、`scripts\fetch_mpv.ps1` 与用户自行放置；mpv 运行时查找支持 `LWP_MPV` 覆盖。
- 自定义壁纸入口：`--wallpaper <目录/wallpaper.json/单个HTML/单个视频>` 或 `LWP_WALLPAPER`（命令行优先），经 `WallpaperPackage` 校验后交给 `PlayerRegistry`；后续接入设置界面/配置文件后替换；`test_resource/` 等本地测试资源不入库。
- **鼠标输入（Step 2 决定）**：`host/input_router` 在隐藏控制窗口注册 RawInput（`RIDEV_INPUTSINK`，被动不拦截）；过滤 = 播放器可交互（`AcceptsInput`）+ 未暂停 + 显示器内 + `WindowFromPoint` 根窗口为 `Progman`/`WorkerW` + 非桌面图标（跨进程 `LVM_HITTEST`，默认跳过；`LWP_INPUT_OVER_ICONS=1` 为临时开关）；屏幕物理坐标 → 显示器局部物理像素；纯移动 16ms 限速并由 `Tick()` 下一拍重取 `GetCursorPos`（规避 WM_INPUT 瞬间位置滞后），按下/抬起/滚轮不节流不丢；`InputEvent` 增加 `displayIndex/mouseButtons/modifiers`；`WebPlayer::OnInput` 映射 WebView2 `SendMouseInput`（MOVE/LEFT/RIGHT/MIDDLE DOWN/UP/WHEEL/LEAVE，`virtualKeys` 含鼠标键与 Shift/Ctrl，无 Alt 位）；`CursorChanged` 尽力 `SetCursor`；调试 `LWP_INPUT_LOG=1`；`pointer` 权限门控留到 Step 4。

---

## 9. 接手 checklist（下次会话/下一个接手人先做这些）

1. 读本文件 + `src\host\desktop_layer.cpp`（挂载/z 序）、`src\host\render_host.cpp`（DComp visual/叠加层/演示内容显隐）、`src\host\input_router.cpp`（RawInput 捕获/过滤/图标命中测试/坐标换算）、`src\core\wallpaper_package.{h,cpp}`（壁纸包校验）、`src\players\player.h`（Player 接口）、`src\players\web\web_player.cpp`（WebView2 composition hosting + `OnInput`/SendMouseInput/CursorChanged）、`src\players\video\video_player.cpp`（mpv 子进程 + 异步 IPC）、`src\core\app.cpp`（看门狗、事件恢复、播放器与输入路由编排）；
2. `cmd /c build.bat` 构建（会自动补 WebView2 SDK 与 mpv）→ 把视频放到 `assets\wallpapers\demo-video\video.mp4` → 运行 `build\bin\LiveWallpaper.exe`；或 `--wallpaper test_resource\...` 测试 web/video 包；Win+D 查看视频壁纸，日志在 `%LOCALAPPDATA%\LiveWallpaper\logs\app.log`；
3. 下一步优先级：**按 `docs/PHASE1_PLAN.md` 做 Step 3（AudioBus/SystemBus/PropertyStore/协议 v2 与自动暂停规则）**；随后 Step 4 键盘/麦克风权限、Step 5 多进程与 UI；补测多屏与系统事件；
4. 阶段 A、Phase 1 MVP、**Step 1 与 Step 2** 已完成；每完成一步都要更新本文档验证记录与已知问题、做脱敏扫描并 commit + push。
