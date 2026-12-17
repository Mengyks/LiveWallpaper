#pragma once

#include <windows.h>

namespace lwp::core {

// 运行主服务（隐藏控制窗口 + 桌面壁纸挂载 + 渲染循环），返回进程退出码
int RunApp(HINSTANCE instance);

}  // namespace lwp::core
