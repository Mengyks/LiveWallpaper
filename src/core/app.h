// ============================================================================
//  core/app —— 主服务（同进程 MVP 阶段）
//
//  负责把桌面挂载层（DesktopLayer）、渲染宿主（RenderHost）、WebView2 播放器
//  （WebPlayer）串起来，并驱动整个程序的生命周期：
//
//    入口：int RunApp(HINSTANCE)
//      └─ 内部创建 App 对象 → App::Run()
//           ├─ 初始化图形（RenderHost::Init）
//           ├─ 初始化桌面挂载层（DesktopLayer::Initialize）
//           ├─ 启动 WebView2 播放器（WebPlayer::Start，异步）
//           ├─ 创建隐藏的顶层控制窗口（收消息/热键/定时器）
//           ├─ 注册热键、会话通知、16ms 渲染定时器、500ms 看门狗定时器
//           ├─ 首次挂载 RebuildDesktop()
//           ├─ 消息循环：响应热键、定时器、显示/电源/会话变化、TaskbarCreated
//           └─ 收到退出请求 → Teardown → 释放资源 → 返回
//
//  这个头文件只暴露一个函数，方便 main.cpp 保持极简。
//  具体实现与成员说明都在 app.cpp 内。
// ============================================================================

#pragma once

#include <windows.h>

namespace lwp::core {

// 运行主服务（隐藏控制窗口 + 桌面壁纸挂载 + 渲染循环），返回进程退出码
int RunApp(HINSTANCE instance);

}  // namespace lwp::core
