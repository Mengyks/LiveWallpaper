// ============================================================================
//  player_host —— 播放器子进程入口（LivaPaperCore.exe --player-host）
//
//  由核心的 RemotePlayer 通过 CreateProcess 启动，/独立于核心运行真正的播放器
//  实现（WebPlayer / VideoPlayer / PicturePlayer）：
//    - 通过 stdin/stdout JSON 行 IPC 接收核心命令（start/attach/detachAll/
//      setPaused/setVolume/setFrameLimit/onInput/properties/audio/system/watchdog/
//      shutdown）；
//    - 在核心提供的桌面宿主窗口内部创建自己的渲染子窗口（WebView2 使用子进程内
//      独立的 D3D11/DirectComposition visual 树；mpv 嵌入该子窗口），把窗口 HWND、
//      内容生效状态（active）、启动失败与日志事件回报给核心；
//    - 核心退出/stdin 关闭时自动退出；退出前优雅关闭播放器与窗口。
// ============================================================================

#pragma once

#include <windows.h>

namespace lwp::player_host {

// 运行播放器子进程（隐藏控制窗口 + IPC 读取线程 + 消息循环），返回退出码。
int RunPlayerHost(HINSTANCE instance);

}  // namespace lwp::player_host
