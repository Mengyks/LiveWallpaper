# LiveWallpaper Phase 1 后续落地计划（交接报告）

> 更新日期：2026-12-17
> 基线提交：`8d6d663`（自定义 HTML 壁纸 + JS 事件协议 v1 已跑通）
> Step 1 已完成（2026-12-17）：壁纸包 + Player 抽象 + mpv 视频播放器，验证记录与性能基线见 HANDOFF.md 4.11~4.12
> Step 2 已完成（2026-12-17）：InputRouter 鼠标交互转发，验证记录见 HANDOFF.md 4.13~4.14
> Step 3 已完成（2026-12-17）：AudioBus / SystemBus / PropertyStore / 协议 v2 / 自动暂停，验证记录见 HANDOFF.md 4.15~4.16
> Step 4 已完成（2026-12-17）：权限模型（pointer/keyboard/microphone/network/system-audio）与 WebView2 安全策略，验证记录见 HANDOFF.md 4.17~4.18
> 仓库：https://github.com/Mengyks/LiveWallpaper
> 目标：把 LiveWallpaper 做成可扩展的壁纸平台接口——能接受 MP4 视频、HTML/CSS/JS 交互页面以及未来的原生场景壁纸，并统一提供鼠标、键盘、麦克风、系统音频、系统信息等能力。

这份文档固定后续实施顺序。每完成一步，都要更新 [HANDOFF.md](../HANDOFF.md) 的验证记录与已知问题，并提交推送到 GitHub。

---

## 0. 当前基线（已完成，不要回退）

- 桌面挂载层：`DesktopLayer`（`src/host/desktop_layer.{h,cpp}`）—— raised desktop 挂载、z 序看门狗、Explorer 重启恢复、失败回滚。
- 渲染宿主：`RenderHost`（`src/host/render_host.{h,cpp}`）—— D3D11/DXGI/DComp、每显示器组合交换链、演示动画 visual、WebView2 叠加 visual `overlayVisual`。
- WebView2 播放器：`WebPlayer`（`src/players/web/web_player.{h,cpp}`）—— 同进程 composition hosting、虚拟主机映射 `https://wallpaper.local/`、`NavigationCompleted`/`ProcessFailed`/`WebMessageReceived`、暂停状态 `paused_`。
- 内容：
  - 默认视频壁纸包：`assets/wallpapers/demo-video/`（`index.html` + 本地 `video.mp4`，视频不入库）；
  - 自定义 HTML：命令行 `--wallpaper <html文件或目录>` 或环境变量 `LWP_WALLPAPER` 覆盖默认包；`test_resource/` 等本地测试资源不入库。
- JS 事件协议 v1：`ready` / `state`（暂停恢复）/ `error`；`Ctrl+Alt+P` 调试暂停热键；v1 解析是简化字符串字段提取。
- 日志：`%LOCALAPPDATA%\LiveWallpaper\logs\app.log`；构建：`cmd /c build.bat`（CMake + Ninja，WebView2 SDK 由脚本下载且不入库）。
- 已知限制：无鼠标/键盘输入转发；无系统音频/麦克风；无属性配置与 UI；视频路径固定为 web 页 `<video>`；未做播放器进程隔离；多屏与部分系统事件因本机硬件受限未实测。

---

## 1. 目标架构总览

```
Core / Host（当前同进程，Step 5 再考虑拆进程）
 ├─ 桌面与生命周期：DesktopLayer / RenderHost / App 看门狗 / PauseState
 ├─ PlayerRegistry（按壁纸类型创建 Player）
 │    ├─ WebPlayer（WebView2 composition hosting，已有）
 │    ├─ VideoPlayer（mpv 子进程，Step 1b；当前先用 HTML <video> 过渡）
 │    └─ ScenePlayer（自研 D3D11，后续阶段）
 ├─ 宿主服务（所有 Player 共享）
 │    ├─ InputRouter   全局鼠标（后续键盘）捕获 → 命中判断 → 注入 Player
 │    ├─ AudioBus      WASAPI loopback → FFT → 128 段频谱（约 30Hz）
 │    ├─ SystemBus     时间、显示器/DPI、电源、全屏/前台、系统媒体信息
 │    └─ PropertyStore 壁纸属性（用户可调参数）读写与持久化
 └─ 事件协议：内容侧 JS/API（版本化 JSON，带权限）
```

两层接口要分清：

1. **宿主侧接口**：壁纸包 manifest + `Player` 抽象 + `HostContext`（显示器、宿主窗口、DComp visual、宿主服务句柄）。
2. **内容侧接口**：壁纸页面/脚本可使用的原生能力与事件（生命周期、属性、指针、键盘、音频、系统信息），受 manifest 权限约束。

### 壁纸包 `wallpaper.json`（Step 1 落地，字段示意）

| 字段 | 说明 |
|---|---|
| `version` | 包格式版本（从 1 开始） |
| `id` / `title` | 唯一标识 / 展示名 |
| `type` | `web` / `video` / 后续 `scene` |
| `entry` | 入口文件：web 为 `index.html`，video 为 `video.mp4` |
| `thumbnail` | 可选预览图（壁纸库用） |
| `properties` | 可选用户属性定义（滑块、颜色、下拉、文件等） |
| `permissions` | 可选权限：`pointer`、`keyboard`、`microphone`、`network`、`system-audio`；默认全部拒绝 |
| `arguments` | 可选播放参数（如 mpv 参数、循环/静音等） |

---

## 2. 落地顺序（按顺序执行）

### Step 1：壁纸包 + Player 抽象 + 视频播放器

**目标**：把“硬编码 demo-video 路径”升级为“壁纸包 + 播放器注册表”，让 MP4 与 HTML 都通过统一入口接入。

- **1a：壁纸包与接口**
  - 新增 `WallpaperPackage`：读取 `wallpaper.json`、校验字段、解析入口路径与权限；目录路径作为包根。
  - 定义 `Player` 抽象 + `PlayerRegistry`：按 `type` 创建播放器；统一生命周期（挂载/卸载/暂停/恢复/重建）与事件入口（输入、音频、系统、属性）。
  - 把现有 `WebPlayer` 收编为一个 Player 实现；`App::StartWebPlayer` 与 `--wallpaper` 改为“找到壁纸包 → registry 选 Player”。
  - 保留兜底：包缺失/校验失败/WebView2 失败时回退清屏色演示动画；重建、Explorer 重启、退出清理行为不回归。
  - 给 `assets/wallpapers/demo-video/` 增加 `wallpaper.json`（`type: web`，入口 `index.html`）。
- **1b：VideoPlayer（mpv 子进程）**
  - 在同一个 `Player` 接口下新增 mpv 后端（参考 `HANDOFF.md` 原 Phase 1 方案）：`--wid` 或 libmpv 渲染、`hwdec=auto-safe`、`loop-file=inf`、`vo=gpu`；进程生命周期与 IPC（JSON）自己封装。
  - `type: video` 包默认走 mpv；`type: web` 包中的 `<video>` 仍然可用。
  - 评估并记录 mpv 与 WebView2 `<video>` 的 CPU/GPU/内存基线（当前 WebView2 1080p 基线约 744MB、GPU 约 19%、硬解已生效），在文档中给出默认选择依据。

**涉及**：`src/players/`、`src/core/app.cpp`、`assets/wallpapers/`、`CMakeLists.txt`、`README.md`、`HANDOFF.md`。

**落地情况（2026-12-17 完成）**：
- 1a：新增 `src/core/wallpaper_package.{h,cpp}`（`wallpaper.json` 解析/校验/权限/入口与路径安全）、`src/common/json.{h,cpp}`、`src/common/text.h`、`src/players/player.h`、`src/players/player_registry.{h,cpp}`；`WebPlayer` 实现 `Player` 接口；`App::StartPlayer` 走“解析壁纸包 → Registry → Start”，失败均有明确日志并回退演示动画；新增 `assets/wallpapers/demo-video/wallpaper.json`；兼容旧 `--wallpaper` 单 HTML/单视频/无清单目录。
- 1b：新增 `src/players/video/video_player.{h,cpp}`（mpv 子进程 `--wid=<宿主HWND>`、`vo=gpu`+`gpu-context=d3d11`、`hwdec=auto-safe`、`loop-file=inf`、`panscan=1.0`、命名管道异步 JSON IPC 暂停/恢复、作业对象防残留）；`RenderHost::SetDemoContentEnabled` 在播放器生效时清空演示 visual，让 mpv 子窗口露出；`scripts/fetch_mpv.ps1` 下载 mpv 到 `third_party/mpv`（不入库），`build.bat`/CMake 自动集成。
- 结果与决策：`type: video` 默认走 mpv；`type: web` 保留 WebView2（`<video>`）；默认 `demo-video` 包保持 `type: web`。同条件 1080p H.264 基线：mpv 404MB/7.3% 单核/GPU 16.0% vs WebView2 721MB/16.4%/30.0%。风险项“`--wid` 在 raised desktop 宿主窗口下”已实测可行（清空演示 visual 后子窗口正常显示在桌面图标下）。
- manifest 说明：`requiredFiles` 为落地时补充的可选字段（默认包用于要求 `video.mp4`）；`arguments` 当前识别 `loop`/`muted`/`hwdec`/`mpvArgs`。

**验收标准**
- [x] 默认 `demo-video` 包正常加载；`black-hole.html` 作为 web 包正常加载（通过 manifest 或 `--wallpaper` 指定目录/文件）。
- [x] `wallpaper.json` 缺失或校验失败时日志明确、回退演示动画，不崩溃。
- [x] `type: video` 的 MP4 包可通过 mpv 循环播放并支持暂停/恢复。
- [x] 强制重挂、Explorer 重启、退出清理、`--wallpaper` 自定义 HTML、无视频兜底全部回归通过。
- [x] Player 接口与 manifest 格式有中文注释和文档，便于新增第三种播放器。

**风险/注意**：mpv 进程的窗口挂载与 DComp/WebView2 叠加关系要先做最小验证；若 `--wid` 在当前 raised desktop 宿主窗口下不可行，评估 libmpv render API 或独立交换链回传，避免破坏已有挂载层。

---

### Step 2：InputRouter —— 鼠标交互转发（先鼠标）

**目标**：让壁纸页面像正常网页一样响应鼠标移动、悬停、点击、滚轮、拖拽（如 `black-hole.html` 的光斑与控制面板按钮）。

- 新增 `InputRouter` 宿主服务：使用 RawInput（`RIDEV_INPUTSINK`）或低级鼠标钩子捕获全局鼠标事件（Lively 用 RawInput；也可参考 as-wallpaper 等库）。
- 命中与过滤规则：
  - 只在光标位于桌面区域且对应壁纸可见/激活时转发（用 `WindowFromPoint` + 顶层窗口判断，避免在普通应用窗口上点击时误触发壁纸）；
  - 桌面图标冲突策略：用图标 ListView 命中测试（`LVM_HITTEST`）或可配置开关决定“点在图标上是否同时转发给壁纸”；
  - 暂停状态（`PauseState`）下不转发输入（与 Wallpaper Engine 暂停语义一致）。
- 坐标换算：屏幕坐标 → 显示器局部物理像素坐标（按 per-monitor / span / duplicate 布局设计，当前单屏实测）。
- 注入 WebView2：调用 `ICoreWebView2CompositionController::SendMouseInput`（MOVE / LEFT/RIGHT/MIDDLE DOWN/UP / WHEEL / LEAVE），并按需处理 `CursorChanged`；输入移动做速率限制，按下/抬起/滚轮不丢。
- `Player` 接口预留 `OnInput(const InputEvent&)`，后续 mpv/scene 播放器可响应或忽略。

**落地情况（2026-12-17 完成）**：
- 新增 `src/host/input_router.{h,cpp}`：控制窗口注册 RawInput 鼠标（`RIDEV_INPUTSINK`，被动不拦截）→ 过滤（播放器可交互 `AcceptsInput()`、未暂停、显示器内、`WindowFromPoint` 根窗口为 `Progman`/`WorkerW`、桌面图标跨进程 `LVM_HITTEST`）→ 屏幕物理坐标换算显示器局部物理像素 → `Player::OnInput`；移动 16ms 限速（由 16ms 定时器 `Tick()` 在下一拍重取 `GetCursorPos`，规避 WM_INPUT 瞬间位置滞后），按下/抬起/滚轮立即转发不丢；桌面图标默认不转发，`LWP_INPUT_OVER_ICONS=1` 为临时开关；`LWP_INPUT_LOG=1` 逐事件调试日志（默认仅状态切换日志）。
- `Player` 接口：`InputEvent` 增加 `displayIndex/mouseButtons/modifiers`；新增 `AcceptsInput()`（`WebPlayer` 返回 true，`VideoPlayer` 保持默认 false 忽略输入）。
- `WebPlayer::OnInput`：MOVE / LEFT/RIGHT/MIDDLE DOWN/UP / WHEEL / LEAVE → `ICoreWebView2CompositionController::SendMouseInput`（`virtualKeys` 含鼠标键与 Shift/Ctrl；WebView2 无 Alt 位）；订阅 `CursorChanged` 并尽力 `SetCursor` 跟随页面光标。
- `App`：`WM_INPUT` 分发、`Start/Stop/Reset/SetMonitors/SetPlayer/Tick` 生命周期接入（重挂/Explorer 重启自动恢复转发，暂停热键立即补发 LEAVE）。
- 验证摘要：`black-hole.html` 光斑跟随（亮度差定量）、面板“引力透镜”开关与“时间倍率”滑块拖拽（需 `LWP_INPUT_OVER_ICONS=1`，因为本机桌面图标压在滑块行上）、普通应用窗口/桌面图标默认不转发且图标可正常选中、暂停门控、重挂/Explorer 重启恢复、默认日志无刷屏均通过；多屏坐标逻辑已写并注释但本机单屏待实测；`CursorChanged` 光标形状跟随未单独肉眼确认；连续输入 CPU 未单独采样。详见 HANDOFF.md 4.13~4.14。

**验收标准**
- [x] `black-hole.html`：鼠标移动时 `pointermove` 光斑跟随；右侧控制面板按钮、滑块可通过鼠标点击/拖动响应。
- [x] 在普通应用窗口（浏览器、编辑器等）上操作时不会误触发壁纸点击。
- [x] 点击桌面图标时行为符合选定的图标冲突策略（不破坏图标正常选中/双击）。
- [x] 暂停（`Ctrl+Alt+P`）后壁纸不再接收鼠标事件；恢复后继续。
- [x] 重挂/Explorer 重启后输入转发自动恢复；不产生明显 CPU 占用或日志刷屏（默认仅状态切换写日志；CPU 数值未单独采样）。
- [x] 多屏坐标换算逻辑写完并注释，本机硬件受限时在文档中注明待实测。

---

### Step 3：AudioBus + SystemBus + 协议 v2（音频/系统/属性/暂停规则）

**目标**：把“内容能感知系统”做成宿主服务与统一事件协议，支持音乐可视化、系统状态、用户可调属性，以及自动暂停规则。

- **AudioBus（系统音频频谱）**：
  - 独立采集线程：WASAPI loopback（`AUDCLNT_STREAMFLAGS_LOOPBACK`）抓默认输出设备 → 降混/重采样 → 窗口函数（如 Hann）+ FFT（1024/2048 点）→ 128 个对数频段（约 20Hz–16kHz）归一化到 [0,1]；约 30Hz 推给需要 `system-audio` 权限的页面。
  - 参考 Lively `--audio`（128 数组）、Wallpaper Engine（左右各 64 段、30Hz）、Sucrose（WASAPI loopback + 128 段对数频谱）。
  - 注意：WASAPI 独占模式不会经过 loopback；默认设备切换要能重建采集。
- **SystemBus / MediaBus**：
  - 时间、显示器/DPI 变化、电池/电源状态、全屏/前台应用检测、会话锁屏；系统媒体信息（GSMTC：标题/艺术家/缩略图）后续接入。
  - 暂停原因汇总到 `PauseState`（用户、全屏应用、电池、锁屏、远程桌面），任一原因存在即暂停；自动暂停规则在此步落地（先用规则检测 + 手动热键验证）。
- **PropertyStore + 属性协议**：
  - 读取壁纸包 `properties` 定义与当前值，持久化到 `%APPDATA%\LiveWallpaper\settings.json`（暂不做 UI，可先手改文件验证）；
  - 宿主→JS 的 `properties` 事件（初始化与变更通知），对应 Lively `livelyPropertyListener` / WE `applyUserProperties` 思路。
- **JS 协议 v2**：
  - 带 `version`、命名空间与权限检查的消息格式（如 `state`/`properties`/`audio`/`system`/`media`/`pointer`/`key`）；宿主侧换正式 JSON 解析库（替代 v1 的简化字符串提取）。
  - 可选：增加 Wallpaper Engine（`wallpaperPropertyListener`、`wallpaperRegisterAudioListener`）与 Lively（`livelyAudioListener`、`livelyPropertyListener`）兼容适配脚本，方便复用现有壁纸（可后移到生态阶段）。

**落地情况（2026-12-17 完成）**：
- `core/pause_state.{h,cpp}`：暂停原因位掩码 `user/fullscreen/battery/locked/remote`，任一原因存在即暂停；`App::ApplyPauseState` 把聚合结果（paused + reasons）交给 `Player::SetPaused` 并让 `InputRouter` 停/恢复转发。`Ctrl+Alt+P` 改为切换 `user` 原因。
- `host/system_bus.{h,cpp}`：主线程 500ms 轮询（无独立线程）：时间/UTC 偏移、电源/电池（`GetSystemPowerStatus`）、显示/DPI（主显示器物理像素 + `GetDpiForSystem`）、远程桌面（`SM_REMOTESESSION`）、全屏前台应用（窗口矩形覆盖整块显示器，排除 Shell/本进程）、会话锁屏（WTS）；`WM_POWERBROADCAST`/`WM_DISPLAYCHANGE`/WTS 即时刷新；约 1Hz 或变化时生成 `SystemState` → `Player::OnSystemState`。测试开关 `LWP_TEST_ON_BATTERY=1` 用于模拟电池供电验证聚合。
- `host/audio_bus.{h,cpp}`：仅当包声明 `system-audio` 权限时启动独立线程（COM MTA）：默认输出设备 WASAPI loopback → 声道平均降混（float32/PCM16/24/32）→ 线性重采样 48kHz → 2048 点 Hann 窗 FFT → 128 个对数频段（20Hz–16kHz）dB 归一化 + 下降平滑（静音归 0）→ 5ms 轮询/30ms 发布（实测约 28–31 帧/秒）；默认设备切换/失效重建；无设备/静音输出全 0 帧；主线程 16ms `TakeFrame` → `Player::OnAudioFrame`（WebPlayer 仅在权限+未暂停+ready 时发 `audio`）。
- `core/property_store.{h,cpp}` + `wallpaper_package` 扩展：`wallpaper.json properties` 支持 `slider/color/dropdown/checkbox/text/file` 并校验；值存 `%APPDATA%\LiveWallpaper\settings.json`（`{"version":1,"wallpapers":{"<id>":{"properties":{...}}}}`）；首次生成文件、手改每 500ms 检测热加载（解析失败不覆盖、告警一次）、`SetValue` 校验+原子写、保留其他壁纸/未知字段；`Player::OnPropertiesChanged` → WebPlayer `properties` 事件（ready 补发）。
- 协议 v2（`common/json` 扩展序列化/修改/比较；删除 `ExtractJsonStringField`）：宿主发送 `version:2`、接收 1/2；`state{paused,reasons[]}`、`properties{values}`、`audio{bands[128]}`、`system{time,power,display,session,fullscreen}`；非法 JSON/非对象/缺 type/不支持版本/未知类型只告警不崩溃；`demo-video` 页升级到 v2（只处理 `state`）。`media`/`pointer`/`key` 预留，`system` 事件不按权限门控（仅非敏感系统信息），`audio` 要求 `system-audio`。
- 验证摘要：测试页（`test_resource/step3-viz`，含 `system-audio` 与 6 种属性）收到约 28–31 帧/秒 128 段 `audio`（静音全 0；临时 10% 音量播放低幅测试音时 `max≈0.020–0.027` 波动，测后恢复静音/0 音量）；全屏窗口/`WM_WTSSESSION_CHANGE` 锁屏注入/手动热键/电池模拟（`LWP_TEST_ON_BATTERY=1`）暂停原因正确聚合且音频/输入同步停止恢复；手改 settings.json 实时更新并重启保持；非法消息只告警；重挂后 state/properties/system 重新同步。未实测：真实物理拔电/远程桌面/真实默认设备切换、多屏细粒度规则。详见 HANDOFF.md 4.15~4.16。

**验收标准**
- [x] 一个简单音频可视化 HTML 能收到约 30Hz 的 128 段 `audio` 数据并随系统播放音乐变化；静音时为接近 0；采集线程不卡主线程（`test_resource/step3-viz`；帧率约 28–31 帧/秒；主线程 16ms 取帧）。
- [x] 全屏应用/电池/锁屏/手动热键等暂停原因能正确聚合，壁纸与音乐可视化同步暂停/恢复（全屏窗口、WTS 消息注入、电池测试开关、热键叠加/取消均验证）。
- [x] 修改属性值后壁纸实时收到 `properties` 事件，重启后保持（手改 `settings.json` 热更新 + 重启后 probe 值保持）。
- [x] 协议 v2 使用正式 JSON 解析，未知消息/非法消息不会崩溃（`common/json` 完整解析；非法/未知消息只写 WARN）。
- [x] 更新 README/HANDOFF 的协议文档与事件说明。

---

### Step 4：键盘与麦克风（权限模型）

**目标**：在可控、可授权的前提下支持键盘交互与麦克风输入。

- **权限模型**：manifest `permissions` 生效；默认拒绝；宿主日志记录授权来源（不记录按键内容/音频内容）；为后续设置 UI 保留开关接口。
- **麦克风**：
  - 首选页面直接用 `navigator.mediaDevices.getUserMedia({ audio: true })`；宿主在 WebView2 `PermissionRequested` 事件中只对 `https://wallpaper.local/` 来源 + manifest 有 `microphone` 权限时返回允许（`Handled=true`），其余拒绝；提示依赖 Windows 隐私设置“允许桌面应用访问麦克风”。
  - 如果后续需要统一频谱管线，可再评估宿主 WASAPI capture + 事件分发。
- **键盘**：
  - WebView2 composition hosting 没有 `SendKeyboardInput`：可选项为“焦点路线”（不适合壁纸，会抢焦点）或“全局捕获 + 注入”（JS 事件桥合成 `KeyboardEvent` / CDP `Input.dispatchKeyEvent`）。
  - 采用后者且严格限制：仅 `keyboard` 权限 + 桌面处于激活状态时捕获；不拦截系统快捷键/输入法/组合键（Alt+Tab、Win、Ctrl+Alt+Del 等）；只在桌面激活期间工作；不做任何按键日志；默认关闭。
  - 处理多语言/输入法与 keydown/keyup 语义，明确键盘交互只针对 opt-in 壁纸。

**落地情况（2026-12-17 完成）**：
- **权限模型**：唯一来源为 `wallpaper.json permissions`，默认全部拒绝；App 启动日志输出权限摘要与授权来源，权限请求/安全拦截日志记录允许/拒绝原因（不记录按键内容/音频内容）。`Player::AcceptsPointer()/AcceptsKeyboard()` 按 manifest 权限返回；InputRouter 鼠标转发要求 `pointer`；单文件 `--wallpaper x.html` 默认无任何权限。
- **键盘**：`App` 仅在有 `keyboard` 权限时 `InputRouter::SetKeyboardEnabled(true)`（才注册 RawInput 键盘，被动捕获不拦截）；仅当前台窗口为 `Progman`/`WorkerW`（桌面激活）且未暂停时转发；过滤 Win 键/组合、Alt+Tab/Alt+F4/Alt+Esc、Ctrl+Shift+Esc、`VK_PROCESSKEY`/`VK_PACKET`（IME）；暂停/切走桌面/关闭权限/重挂时补发 KeyUp；协议 v2 新增 `key` 消息（`event/key/code/keyCode/repeat/shiftKey/ctrlKey/altKey/metaKey`），仅 keyboard 权限页面注入 DOM 适配脚本合成 `KeyboardEvent`（`isTrusted=false`，不追求完整 IME/快捷键语义）；不记录任何按键内容日志。
- **麦克风**：WebView2 `add_PermissionRequested`：`MICROPHONE` 仅虚拟主机来源（`https://wallpaper.local/`）+ manifest 权限时 `ALLOW`，其余 `DENY`，`SavesInProfile=FALSE`；`LOCAL_NETWORK`/`LOOPBACK_NETWORK` 按 `network` 权限；页面使用标准 `getUserMedia({audio:true})`，Windows 隐私“允许桌面应用访问麦克风”仍生效；页面/宿主日志对拒绝与错误给出可理解原因（不含音频内容）。
- **安全策略**：所有页面禁用上下文菜单/DevTools/脚本对话框/状态栏/缩放；`NavigationStarting` 仅允许 `https://wallpaper.local/`（外链一律取消）；`NewWindowRequested` 拒绝；`DownloadStarting` 取消；`WebResourceRequested` 外部 http/https/ws/wss 未授予 `network` 时返回 403。修复被取消外链导航导致的 `NavigationCompleted(isSuccess=false)` 不再把已活跃页面判为不可用。
- 验证摘要：默认拒绝页（`step4-security`）外链导航/弹窗/下载/外网/麦克风全部被拒且无权限输入计数全 0；键盘页（`step4-kb`）F12/Shift+A DOM 事件正确、焦点离开桌面自动补发 KeyUp、暂停期间不转发、其他窗口焦点不转发；麦克风页（`step4-mic`）获得麦克风（1 轨 48kHz）且派生音量随环境声变化、`network` 下本地 HTTP fetch 成功、异源 iframe 麦克风 NotAllowedError；指针页（`step4-pointer`）`pointer` 权限正向移动生效且键盘未授权不转发；默认 `demo-video` 回归通过。未实测：Windows 隐私 Deny 切换、WebSocket 屏蔽、文件选择器/打印等浏览器 UI。详见 HANDOFF.md 4.17~4.18。

**验收标准**
- [x] 带麦克风权限的测试页能弹出/获得麦克风并随声音可视化；未声明权限或非虚拟主机来源一律拒绝；关闭 Windows 麦克风权限时日志给出可理解错误（授权成功路径与 manifest 默认拒绝 NotAllowedError 日志已验证；OS 隐私 Deny 切换未实测）。
- [x] 带键盘权限的测试页能在桌面激活时收到键盘事件（可映射到画面变化）；在其他应用输入/焦点不在桌面时不会收到。
- [x] 无权限壁纸无法触发鼠标外输入；安全测试（外链导航、弹窗、下载、mic 请求）默认被拒绝。

---

### Step 5：多进程、操作界面与生态

**目标**：把“接口化”推进到产品形态：UI 独立进程、播放器隔离、壁纸库与包导入导出。

- **UI 进程**：托盘、壁纸库、属性编辑、规则/暂停设置、热键配置；核心服务与 UI 通过命名管道/本地 IPC（JSON 或 gRPC 风格）通信；UI 崩溃不影响壁纸播放。
- **播放器进程隔离**（参考 Lively 模式）：
  - 核心服务管理桌面挂载/z 序/显示器/看门狗/输入/音频/暂停规则；
  - 每个壁纸实例一个 Player 子进程（WebView2/mpv），子进程创建窗口并渲染，通过 stdout/命名管道 JSON 把 HWND 交给核心挂载；输入/音频/属性/暂停经 IPC 下发；
  - 单个播放器崩溃只影响该壁纸，核心自动重启/回退。
  - 注意：当前同进程方案已经可工作，拆分应在 Step 1–4 接口稳定后再做。
- **壁纸库与打包**：壁纸导入/导出（文件夹/zip）、缩略图、收藏；可选兼容 Lively/WE 包格式适配器。
- **设置/自启动/单实例**：HKCU Run、单实例互斥量、日志导出等 Phase 4 内容可逐步并入。

**验收标准**
- [x] UI 独立进程可启停壁纸、切换壁纸包、修改属性并实时生效。
- [x] 杀掉播放器子进程后核心能检测到并恢复/回退演示动画，其他显示器不受影响。（本机单屏验证 player-host 强杀恢复；多屏待实测）
- [x] 壁纸库支持导入本地包并持久化；重启软件恢复上次壁纸。
- [ ] 多显示器与系统事件（锁屏/解锁、睡眠唤醒、分辨率变化、虚拟桌面、关闭桌面图标）在可用硬件上补测并记录。

**落地情况（2026-12-17 更新）**：
- **UI 独立进程 + IPC**：`MSLiveWallpaper.exe` 与核心 `LiveWallpaper.exe --managed` 已通过 stdin/stdout JSON 行 IPC 整合（4.19~4.20、4.23~4.25），验证项 1、3 已通过。
- **播放器子进程隔离（4.26）**：`LiveWallpaper.exe --player-host` PlayerHost 子进程 + 核心 `RemotePlayer` 代理（IPC、作业对象、崩溃检测、500ms→5s 退避重启、状态重同步、连续 5 次异常回退演示动画）；web/video/gif/image 均已在子进程内验证，强杀 player-host 后核心检测并在约 0.8s 内重启恢复（视频/Web/图片/输入/音频/属性/暂停/桌面重建/退出清理全部验证）；验证项 2 已通过（多显示器仍单屏环境未实测）。详见 `docs/UI_PROTOTYPE.md` 6.4。
- **预览加载修复（4.27）**：关闭 WebView2 SmartScreen 导航节流 + 修复 UI WebView2 释放重建后的预览虚拟主机映射；预览 iframe 加载由 ~2020ms 降至 ~18–72ms，隐藏 10 秒重建后仍正常。详见 `docs/UI_PROTOTYPE.md` 6.4。
- **UI 增强（4.28）**：壁纸收藏（`favorites` 置顶）、卡片删除（确认后物理删除；当前壁纸自动切换/回退后再删）、文件拖放导入（WebView2 `postMessageWithAdditionalObjects` 真实路径）、主题适配品牌图标与多尺寸 `.exe` 图标、卡片网格去预留黑框/悬停底部名称浮层/悬停与选中均微放大。
- **剩余**：zip 导入/导出、规则/热键/暂停设置界面、多屏与系统事件补测、播放器子进程心跳/双显卡适配器核查。

---

## 3. 跨步骤约定（每次都要遵守）

- 构建：`cmd /c build.bat`（VS Build Tools + CMake/Ninja + WebView2 SDK 1.0.4402.50 自动下载）；产物 `build\bin\LiveWallpaper.exe`。
- 日志：`%LOCALAPPDATA%\LiveWallpaper\logs\app.log`；新功能的关键节点、失败原因、重试节流都要写日志；日志文件不入库。
- 兜底原则：任何新 Player/服务失败都不能弄坏桌面——回退演示动画或关闭对应功能；桌面挂载失败由看门狗重试；退出必须恢复 `DefView + WorkerW` 结构。
- 安全原则：任意第三方 HTML 视为不可信；虚拟主机仅映射壁纸包目录；默认拒绝新窗口/外部导航/文件选择/麦克风；权限来自 manifest 并可在未来 UI 中关闭；不记录用户按键或麦克风内容。
- 公开仓库脱敏：不提交个人账号、私人邮箱、本机用户目录路径；`third_party/`、`build/`、`.vscode/c_cpp_properties.json`、`assets/default_wallpapers/**/*.mp4|webm`、`/wallpapers/`、`/test_resource/` 均不入库；提交作者使用 GitHub noreply 邮箱。
- 本机验证方式：日志（UTF-8）+ Win+D 截图/像素采样 + `WM_HOTKEY` 注入（本机 `Ctrl+Alt+Q` 被外部程序占用返回 1409，其余热键通常可用）；不擅自做真实锁屏/睡眠/改分辨率测试；多屏因硬件受限暂缓。
- 每一步完成后：更新 HANDOFF.md（已完成内容、验证记录、已知问题、路线图勾选）、README.md（对外用法）、必要时补充代码中文注释；做脱敏扫描；`git commit` 并 `git push origin main`。

---

## 4. 风险与待决策点

1. **输入捕获方案**：RawInput（异步、不依赖前台，Lively 做法）vs 低级鼠标/键盘钩子（实现简单但回调必须极快，且系统可能静默移除）。建议鼠标先 RawInput；键盘用低级钩子/RawInput + 严格门控。
2. **桌面图标冲突策略**：点击图标时是否同时转发给壁纸；需要 LVM_HITTEST 判断图标区域，做成可配置项。
3. **键盘注入方式**：JS 事件桥合成 `KeyboardEvent`（不依赖页面键盘实现）vs CDP `Input.dispatchKeyEvent`（更接近真实浏览器输入但需要 DevTools 协议）；先做 opt-in 的最小事件桥并明确不支持完整浏览器快捷键。
4. **视频后端**：HTML `<video>`（实现简单、与 Web API/JS 统一、内存偏高）vs mpv 子进程（低占用、编码广、需要 IPC/窗口集成）；Step 1 同时保留两者，按基线决定默认后端。
5. **进程拆分时机**：接口稳定前保持同进程（WebView2 已自带多进程与 `ProcessFailed`）；引入第三方壁纸库/UI 前再按 Lively 模式拆播放器进程。
6. **音频采集**：系统音频只能宿主 WASAPI loopback；麦克风优先标准 `getUserMedia` + WebView2 权限事件；是否统一成宿主采集取决于后续性能/权限体验。
7. **包兼容**：是否兼容 Wallpaper Engine / Lively 的包与 JS API；建议先定义自己的 `wallpaper.json` + v2 协议，再加导入/兼容适配器。

---

## 5. 参考方案与资料

- Lively Wallpaper：https://github.com/rocksdanister/lively
  - API 索引：https://github.com/rocksdanister/lively/wiki/API
  - Web Guide IV（属性/交互）：https://github.com/rocksdanister/lively/wiki/Web-Guide-IV-:-Interaction
  - Web Guide V（音频/媒体/系统数据）：https://github.com/rocksdanister/lively/wiki/Web-Guide-V-:-System-Data
  - 输入转发与桌面层参考：`WinDesktopCore.cs`（仓库内 `src/Lively/Lively/Core/WinDesktopCore.cs`）
- Wallpaper Engine Web 壁纸文档：
  - 总览：https://docs.wallpaperengine.io/en/web/overview.html
  - `wallpaperPropertyListener`：https://docs.wallpaperengine.io/en/web/api/propertylistener.html
- Sucrose（类型 × 引擎矩阵、系统音频 API）：https://github.com/Taiizor/Sucrose
  - 音频 API：https://github.com/Taiizor/Sucrose/wiki/Create-Audio-API
- WebView2：
  - Composition Controller（`SendMouseInput` / `RootVisualTarget` / 光标）：https://learn.microsoft.com/en-us/microsoft-edge/webview2/reference/win32/icorewebview2compositioncontroller
  - 权限事件：https://learn.microsoft.com/en-us/microsoft-edge/webview2/reference/win32/icorewebview2permissionrequestedeventargs
- 系统音频采集：WASAPI Loopback Recording：https://learn.microsoft.com/en-us/windows/win32/coreaudio/loopback-recording
- 通用窗口挂载与输入转发参考：https://github.com/thembalawi/as-wallpaper
