# 动态壁纸项目交接报告（HANDOFF）

> 更新日期：2026-12-17
> 仓库：https://github.com/Mengyks/LiveWallpaper
> 当前阶段：**Phase 0（桌面挂载 + DirectComposition 最小验证）已完成**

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
| 显示器 | 开发机单屏 1280×800（多屏代码已写，但本机**无法实测**） |
| 显卡 | 双显卡（AMD 核显 + NVIDIA 独显），目前使用默认适配器 |
| 编译器 | MSVC 14.44（VS 2022 Build Tools）+ Windows SDK 10.0.26100.0 |
| 编辑器 | VS Code + C/C++ 扩展 + CMake Tools |

开发约定：**不要以管理员身份运行本程序或编辑器**（标准用户运行；提权进程受 UIPI/完整性级别限制，可能操作不了 Shell 窗口）。

---

## 3. 文件清单与构建方式

```
LiveWallpaper\                   ← 仓库根目录
├─ HANDOFF.md                     ← 本文件
├─ .gitignore                     ← 忽略构建产物与本机配置
├─ build.bat                      ← 构建脚本（当前编译 Module2）
├─ .vscode\
│   ├─ tasks.json                 ← Ctrl+Shift+B 调 build.bat
│   ├─ launch.json                ← F5 用 cppvsdbg 调试 build\main.exe
│   └─ c_cpp_properties.json      ← IntelliSense（MSVC + Windows SDK 头文件路径）
├─ Win32Study\
│   ├─ Module1\main.cpp           ← 学习用：Win32 窗口 + D3D11 清屏动画（保留）
│   └─ Module2\main.cpp           ← Phase 0 成果：DComp 窗口挂桌面 + 自恢复（当前 main）
└─ build\                         ← 输出 main.exe / main.obj / main.pdb / main.ilk
```

构建与运行：

- VS Code 打开仓库根目录 → `Ctrl+Shift+B` 构建 → `F5` 或直接运行 `build\main.exe`；
- 命令行：`cmd /c build.bat`（其中 vcvars64.bat 路径按本机 VS Build Tools 安装位置调整）；
- 更换主源文件：改 `build.bat` 里的 `Win32Study\Module2\main.cpp`（库目前用源码内 `#pragma comment(lib, ...)` 自动链接；多文件后建议换 CMake）。

Module2 的全局热键：

| 热键 | 作用 |
|---|---|
| `Ctrl+Alt+Q` | 退出程序（销毁宿主窗口，桌面恢复原样） |
| `Ctrl+Alt+R` | 强制重新挂载（测恢复逻辑，不用重启 explorer） |

---

## 4. 已完成内容（Phase 0）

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

---

## 5. 已知问题 / 待验证清单

- 多显示器（副屏负坐标、不同 DPI、外接屏热插拔）未实测。
- 换系统壁纸（`SPI_SETDESKWALLPAPER` 会销毁 Shell 的 WorkerW）、锁屏/解锁、睡眠/唤醒、虚拟桌面切换、分辨率/缩放变化——逻辑已写，未逐项验收。
- 关闭“显示桌面图标”时 Shell 行为未知（Lively 曾遇到挂载失败），需要实测。
- 交互壁纸的鼠标输入未做：壁纸在 DefView 之下默认收不到点击；鼠标视差可用光标位置轮询，点击类交互需要额外机制（低级钩子/透明命中层），放到二期。
- 双显卡（780M + RTX 4060）适配器选择与功耗未处理，目前用默认适配器。
- 只在 26H2 验证过；24H2 / 25H2 / 23H2 / Win10 未测。
- 兼容性要持续观察：Windows 大版本更新后先用 Spy++ 或现有探测方式核对窗口树（Lively issue #2074 / FeatherWall 文档是可靠信息源）。
- 当前只是清屏颜色 demo，无真实内容；单文件工程，无日志/配置/单实例/托盘。

---

## 6. 下一步路线图

### 阶段 A：收口与加固（建议 1–2 天）

- [ ] 接第二块显示器验证多屏（负坐标、不同 DPI、`WM_DISPLAYCHANGE` 热插拔是否重建正确）
- [ ] 逐项验收系统事件：换壁纸、Win+D、虚拟桌面、锁屏/解锁、睡眠唤醒、分辨率变化、关闭桌面图标
- [x] `git init` 并对齐 GitHub 远端 `Mengyks/LiveWallpaper`（公开仓库，已完成首次脱敏）
- [ ] 把 Module2 的挂载逻辑抽成可复用模块（如 `src/host/desktop_layer.{h,cpp}`：Host 封装 + z 序看门狗 + 重挂），引入 CMake（或至少多文件构建）
- [ ] 加最简日志 + 启动自检/回退（失败时不要弄坏桌面）
- [ ] 确定目录结构，建议：
  ```
  src\
    common\     日志、配置、IPC 协议
    core\       主服务：托盘、自启动、显示器/壁纸管理、规则、看门狗
    host\       桌面挂载层（从 Module2 提炼）+ DComp 渲染宿主
    players\    video(mpv) / web(webview2) / scene(自研 d3d11)
    ui\         设置界面
  ```

### 阶段 B：Phase 1 — 视频壁纸 MVP（核心可用）

目标：本地视频文件循环播放为桌面壁纸，低占用、能暂停、重启可恢复。

- **视频播放选型**（先做 1，2 作为备选/去 GPL 方案）：
  1. **libmpv 子进程 + 自有窗口**（推荐先做，Lively 同款路线）：独立进程，mpv 通过 `--wid=<hwnd>` 直接渲染到我们的宿主窗口（窗口挂载复用 Module2）；IPC 用命名管道或 stdin/stdout JSON；关注参数 `hwdec=auto-safe`、`loop-file=inf`、`vo=gpu`。注意 mpv 官方构建是 GPL，闭源分发需评估或自建 LGPL 构建。
  2. **Media Foundation + `ID3D11VideoProcessor`**（无外部依赖、许可干净）：硬解 → NV12→BGRA blit 到组合交换链后台缓冲（注意 flip-model 后备缓冲不能 `CopyResource`，要走视频处理器 blit）；编解码覆盖依赖系统，工作量大，作为备选。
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
- Demo 热键约定：`Ctrl+Alt+Q` 退出、`Ctrl+Alt+R` 重挂。
- 公开仓库脱敏约定：不提交个人账号、私人邮箱、本机用户目录路径；提交作者使用 GitHub noreply 邮箱；`build/`、`.vs/` 与本机相关配置（`.vscode/c_cpp_properties.json`）不入库。

---

## 9. 接手 checklist（下次会话/下一个接手人先做这些）

1. 读本文件 + `Win32Study\Module2\main.cpp` 顶部注释，重点看 `FindDesktopHost`、`AttachWindow`、`EnsureDesktopZOrder`、`CreateGraphicsForSlot`；
2. `Ctrl+Shift+B` 编译、运行 `build\main.exe`，按 Win+D 看效果，按 `Ctrl+Alt+Q` 退出；
3. 接第二块显示器（或改分辨率/缩放）做阶段 A 的多屏与系统事件验收；
4. 先完成阶段 A 的代码收口（模块化 + CMake + 最简日志），再开始 Phase 1 的 libmpv 最小验证。
