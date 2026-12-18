// ============================================================================
//  players/web/web_player 实现
//
//  阅读顺序建议：
//    Start → Attach → CreateController → OnControllerCreated → SetEntryActive
//    → CloseEntry / DetachAll
//
//  关键概念：
//    - 所有 WebView2 创建接口都是异步的（回调通过 WRL::Callback 包装；回调在当前
//      UI 线程由消息循环派发，不需要加锁/不能阻塞）。
//    - 回调里只捕获 `this` 和 displayIndex；要用条目时重新 FindEntry(index)，
//      因为回调到达前上层可能已经 DetachAll 把条目清掉了。
//    - WebView2 的页面资源通过虚拟主机名访问：
//        SetVirtualHostNameToFolderMapping(L"wallpaper.local", assetDir, ALLOW)
//        → https://wallpaper.local/index.html 实际读取 assetDir\index.html
//      好处：相当于同源 http(s) 页面，<video>/fetch/模块脚本/CORS 都正常，
//      不需要把本地路径拼成 file://，也方便以后隔离不同壁纸的资源目录。
// ============================================================================

#include "players/web/web_player.h"

#include "common/log.h"
#include "common/text.h"

#include "WebView2EnvironmentOptions.h"

#include <wrl.h>

#include <tlhelp32.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <filesystem>
#include <format>
#include <string>
#include <utility>
#include <vector>

namespace lwp::players {
namespace {

// WebView2 用户数据目录（浏览器缓存/cookie/GPUCache 等）：
//   %LOCALAPPDATA%\LivaPaperCore\WebView2
// 每个用户独立、无需管理员权限；不入库（在 LOCALAPPDATA 里，不在仓库目录）
std::wstring WebViewUserDataFolder()
{
    wchar_t buf[MAX_PATH];
    const DWORD n = GetEnvironmentVariableW(L"LOCALAPPDATA", buf, MAX_PATH);
    std::filesystem::path dir;
    if (n > 0 && n < MAX_PATH)
    {
        dir = std::filesystem::path(buf) / L"LivaPaperCore" / L"WebView2";
    }
    else
    {
        std::error_code ec;
        dir = std::filesystem::temp_directory_path(ec) / L"LivaPaperCore" / L"WebView2";
    }
    std::error_code ec;
    std::filesystem::create_directories(dir, ec);
    return dir.wstring();
}

// 宽字符（WebView2 返回的 JSON 是宽字符）转 UTF-8，便于日志/字符串处理
std::string WideToUtf8(std::wstring_view text)
{
    if (text.empty())
    {
        return {};
    }
    const int size = WideCharToMultiByte(
        CP_UTF8, 0, text.data(), static_cast<int>(text.size()), nullptr, 0, nullptr, nullptr);
    if (size <= 0)
    {
        return {};
    }
    std::string out(static_cast<size_t>(size), '\0');
    WideCharToMultiByte(
        CP_UTF8, 0, text.data(), static_cast<int>(text.size()), out.data(), size, nullptr, nullptr);
    return out;
}

// 把相对路径编码成 URL 路径（保留 '/' 和 RFC3986 unreserved 字符，其余按 UTF-8 字节 %XX 编码），
// 例如 "black-hole.html" → "black-hole.html"，"我的 壁纸.html" → "%E6%88%91%E7%9A%84%20%E5%A3%81%E7%BA%B8.html"
std::wstring EncodeUrlPath(const std::wstring& path)
{
    const std::string utf8 = WideToUtf8(path);
    std::string out;
    char hex[4];
    for (const unsigned char c : utf8)
    {
        const bool unreserved =
            (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') ||
            c == '-' || c == '.' || c == '_' || c == '~' || c == '/';
        if (unreserved)
        {
            out.push_back(static_cast<char>(c));
        }
        else
        {
            std::snprintf(hex, sizeof(hex), "%%%02X", c);
            out += hex;
        }
    }
    // 编码结果全是 ASCII，直接逐字节转成宽字符即可
    return std::wstring(out.begin(), out.end());
}

// 构造协议 v2 消息骨架：{"version":2,"type":"..."}
json::Value MakeProtocolMessage(const char* type)
{
    json::Value message = json::Value::MakeObject({});
    message.Set("version", json::Value::MakeNumber(2));
    message.Set("type", json::Value::MakeString(type));
    return message;
}

// 把逗号分隔的暂停原因列表拆成字符串数组（"user,fullscreen" → ["user","fullscreen"]）
std::vector<std::string> SplitCsv(std::string_view text)
{
    std::vector<std::string> out;
    std::size_t start = 0;
    while (start < text.size())
    {
        std::size_t comma = text.find(',', start);
        if (comma == std::string_view::npos)
        {
            comma = text.size();
        }
        if (comma > start)
        {
            out.emplace_back(text.substr(start, comma - start));
        }
        start = comma + 1;
    }
    return out;
}

// ---- Step 4：权限/安全策略辅助 ----

// 虚拟主机来源检查：仅接受 https://wallpaper.local/ 下的 URI
bool IsWallpaperLocalUri(const std::wstring& uri)
{
    constexpr wchar_t kPrefix[] = L"https://wallpaper.local/";
    constexpr std::size_t kPrefixLen = (sizeof(kPrefix) / sizeof(kPrefix[0])) - 1;
    return uri.size() >= kPrefixLen && _wcsnicmp(uri.c_str(), kPrefix, kPrefixLen) == 0;
}

// 是否属于需要 network 权限的外部网络协议（http/https/ws/wss）
bool IsNetworkSchemeUri(const std::wstring& uri)
{
    auto startsWith = [&uri](const wchar_t* prefix) {
        const std::size_t len = wcslen(prefix);
        return uri.size() >= len && _wcsnicmp(uri.c_str(), prefix, len) == 0;
    };
    return startsWith(L"http://") || startsWith(L"https://") || startsWith(L"ws://") ||
           startsWith(L"wss://");
}

const char* PermissionKindName(COREWEBVIEW2_PERMISSION_KIND kind)
{
    switch (kind)
    {
    case COREWEBVIEW2_PERMISSION_KIND_MICROPHONE: return "microphone";
    case COREWEBVIEW2_PERMISSION_KIND_CAMERA: return "camera";
    case COREWEBVIEW2_PERMISSION_KIND_GEOLOCATION: return "geolocation";
    case COREWEBVIEW2_PERMISSION_KIND_NOTIFICATIONS: return "notifications";
    case COREWEBVIEW2_PERMISSION_KIND_OTHER_SENSORS: return "other-sensors";
    case COREWEBVIEW2_PERMISSION_KIND_CLIPBOARD_READ: return "clipboard-read";
    case COREWEBVIEW2_PERMISSION_KIND_LOCAL_NETWORK: return "local-network";
    case COREWEBVIEW2_PERMISSION_KIND_LOOPBACK_NETWORK: return "loopback-network";
    default: return "other";
    }
}

// 物理扫描码 → DOM KeyboardEvent.code（US 物理键位；extended 表示 E0 前缀的扩展键）
std::string CodeFromScanCode(std::uint32_t scan, bool extended)
{
    if (extended)
    {
        switch (scan)
        {
        case 0x1C: return "NumpadEnter";
        case 0x1D: return "ControlRight";
        case 0x35: return "NumpadDivide";
        case 0x37: return "PrintScreen";
        case 0x38: return "AltRight";
        case 0x47: return "Home";
        case 0x48: return "ArrowUp";
        case 0x49: return "PageUp";
        case 0x4B: return "ArrowLeft";
        case 0x4D: return "ArrowRight";
        case 0x4F: return "End";
        case 0x50: return "ArrowDown";
        case 0x51: return "PageDown";
        case 0x52: return "Insert";
        case 0x53: return "Delete";
        case 0x5B: return "MetaLeft";
        case 0x5C: return "MetaRight";
        default: break;
        }
    }
    switch (scan)
    {
    case 0x01: return "Escape";
    case 0x02: return "Digit1";
    case 0x03: return "Digit2";
    case 0x04: return "Digit3";
    case 0x05: return "Digit4";
    case 0x06: return "Digit5";
    case 0x07: return "Digit6";
    case 0x08: return "Digit7";
    case 0x09: return "Digit8";
    case 0x0A: return "Digit9";
    case 0x0B: return "Digit0";
    case 0x0C: return "Minus";
    case 0x0D: return "Equal";
    case 0x0E: return "Backspace";
    case 0x0F: return "Tab";
    case 0x10: return "KeyQ";
    case 0x11: return "KeyW";
    case 0x12: return "KeyE";
    case 0x13: return "KeyR";
    case 0x14: return "KeyT";
    case 0x15: return "KeyY";
    case 0x16: return "KeyU";
    case 0x17: return "KeyI";
    case 0x18: return "KeyO";
    case 0x19: return "KeyP";
    case 0x1A: return "BracketLeft";
    case 0x1B: return "BracketRight";
    case 0x1C: return "Enter";
    case 0x1D: return "ControlLeft";
    case 0x1E: return "KeyA";
    case 0x1F: return "KeyS";
    case 0x20: return "KeyD";
    case 0x21: return "KeyF";
    case 0x22: return "KeyG";
    case 0x23: return "KeyH";
    case 0x24: return "KeyJ";
    case 0x25: return "KeyK";
    case 0x26: return "KeyL";
    case 0x27: return "Semicolon";
    case 0x28: return "Quote";
    case 0x29: return "Backquote";
    case 0x2A: return "ShiftLeft";
    case 0x2B: return "Backslash";
    case 0x2C: return "KeyZ";
    case 0x2D: return "KeyX";
    case 0x2E: return "KeyC";
    case 0x2F: return "KeyV";
    case 0x30: return "KeyB";
    case 0x31: return "KeyN";
    case 0x32: return "KeyM";
    case 0x33: return "Comma";
    case 0x34: return "Period";
    case 0x35: return "Slash";
    case 0x36: return "ShiftRight";
    case 0x37: return "NumpadMultiply";
    case 0x38: return "AltLeft";
    case 0x39: return "Space";
    case 0x3A: return "CapsLock";
    case 0x3B: return "F1";
    case 0x3C: return "F2";
    case 0x3D: return "F3";
    case 0x3E: return "F4";
    case 0x3F: return "F5";
    case 0x40: return "F6";
    case 0x41: return "F7";
    case 0x42: return "F8";
    case 0x43: return "F9";
    case 0x44: return "F10";
    case 0x45: return "NumLock";
    case 0x46: return "ScrollLock";
    case 0x47: return "Numpad7";
    case 0x48: return "Numpad8";
    case 0x49: return "Numpad9";
    case 0x4A: return "NumpadSubtract";
    case 0x4B: return "Numpad4";
    case 0x4C: return "Numpad5";
    case 0x4D: return "Numpad6";
    case 0x4E: return "NumpadAdd";
    case 0x4F: return "Numpad1";
    case 0x50: return "Numpad2";
    case 0x51: return "Numpad3";
    case 0x52: return "Numpad0";
    case 0x53: return "NumpadDecimal";
    case 0x57: return "F11";
    case 0x58: return "F12";
    default: return "Unidentified";
    }
}

// 虚拟键码 → DOM KeyboardEvent.key（基础 US 字母/数字/常用控制键；不处理 IME 组合输入）
std::string KeyFromVk(std::uint32_t vk, bool shift)
{
    if (vk >= 'A' && vk <= 'Z')
    {
        bool upper = shift;
        if ((GetAsyncKeyState(VK_CAPITAL) & 1) != 0)
        {
            upper = !upper;
        }
        return std::string(1, static_cast<char>(vk - 'A' + (upper ? 'A' : 'a')));
    }
    if (vk >= '0' && vk <= '9')
    {
        static constexpr char kShiftedDigits[] = ")!@#$%^&*(";
        if (shift)
        {
            return std::string(1, kShiftedDigits[vk - '0']);
        }
        return std::string(1, static_cast<char>('0' + (vk - '0')));
    }
    if (vk >= VK_NUMPAD0 && vk <= VK_NUMPAD9)
    {
        return std::string(1, static_cast<char>('0' + (vk - VK_NUMPAD0)));
    }
    if (vk >= VK_F1 && vk <= VK_F12)
    {
        return std::format("F{}", vk - VK_F1 + 1);
    }
    switch (vk)
    {
    case VK_BACK: return "Backspace";
    case VK_TAB: return "Tab";
    case VK_CLEAR: return "Clear";
    case VK_RETURN: return "Enter";
    case VK_SHIFT:
    case VK_LSHIFT:
    case VK_RSHIFT: return "Shift";
    case VK_CONTROL:
    case VK_LCONTROL:
    case VK_RCONTROL: return "Control";
    case VK_MENU:
    case VK_LMENU:
    case VK_RMENU: return "Alt";
    case VK_CAPITAL: return "CapsLock";
    case VK_ESCAPE: return "Escape";
    case VK_SPACE: return " ";
    case VK_PRIOR: return "PageUp";
    case VK_NEXT: return "PageDown";
    case VK_END: return "End";
    case VK_HOME: return "Home";
    case VK_LEFT: return "ArrowLeft";
    case VK_UP: return "ArrowUp";
    case VK_RIGHT: return "ArrowRight";
    case VK_DOWN: return "ArrowDown";
    case VK_INSERT: return "Insert";
    case VK_DELETE: return "Delete";
    case VK_SNAPSHOT: return "PrintScreen";
    case VK_NUMLOCK: return "NumLock";
    case VK_SCROLL: return "ScrollLock";
    case VK_MULTIPLY: return "*";
    case VK_ADD: return "+";
    case VK_SUBTRACT: return "-";
    case VK_DECIMAL: return ".";
    case VK_DIVIDE: return "/";
    case VK_OEM_1: return shift ? ":" : ";";
    case VK_OEM_PLUS: return shift ? "+" : "=";
    case VK_OEM_COMMA: return shift ? "<" : ",";
    case VK_OEM_MINUS: return shift ? "_" : "-";
    case VK_OEM_PERIOD: return shift ? ">" : ".";
    case VK_OEM_2: return shift ? "?" : "/";
    case VK_OEM_3: return shift ? "~" : "`";
    case VK_OEM_4: return shift ? "{" : "[";
    case VK_OEM_5: return shift ? "|" : "\\";
    case VK_OEM_6: return shift ? "}" : "]";
    case VK_OEM_7: return shift ? "\"" : "'";
    case VK_LWIN:
    case VK_RWIN: return "Meta";
    default: return "";
    }
}

// 协议 v2 key 消息：键盘事件（不含任何日志输出，避免记录按键内容）
std::wstring BuildKeyMessage(const InputEvent& event)
{
    const bool shift = (event.modifiers & input_flags::kModifierShift) != 0;
    const bool ctrl = (event.modifiers & input_flags::kModifierCtrl) != 0;
    const bool alt = (event.modifiers & input_flags::kModifierAlt) != 0;
    json::Value message = MakeProtocolMessage("key");
    message.Set("event", json::Value::MakeString(
                            event.type == InputEvent::Type::KeyDown ? "down" : "up"));
    message.Set("key", json::Value::MakeString(KeyFromVk(event.keyCode, shift)));
    message.Set("code",
                json::Value::MakeString(CodeFromScanCode(event.scanCode, event.extended)));
    message.Set("keyCode", json::Value::MakeNumber(event.keyCode));
    message.Set("repeat", json::Value::MakeBool(event.repeat));
    message.Set("shiftKey", json::Value::MakeBool(shift));
    message.Set("ctrlKey", json::Value::MakeBool(ctrl));
    message.Set("altKey", json::Value::MakeBool(alt));
    message.Set("metaKey", json::Value::MakeBool(false));
    return text::Utf8ToWide(json::Serialize(message));
}

// 键盘适配脚本（仅 keyboard 权限页面注入）：把协议 v2 `key` 消息合成为 DOM KeyboardEvent。
// 合成事件 isTrusted=false；不追求完整浏览器快捷键/IME 语义（opt-in 壁纸的最小事件桥）。
constexpr wchar_t kKeyboardBridgeScript[] = LR"JS(
(() => {
  const bridge = window.chrome && window.chrome.webview;
  if (!bridge || window.__lwpKeyboardBridgeInstalled) return;
  window.__lwpKeyboardBridgeInstalled = true;
  bridge.addEventListener('message', (event) => {
    const m = event.data;
    if (!m || m.type !== 'key' || (m.event !== 'down' && m.event !== 'up')) return;
    const type = m.event === 'down' ? 'keydown' : 'keyup';
    let ev;
    try {
      ev = new KeyboardEvent(type, {
        key: m.key || '',
        code: m.code || '',
        bubbles: true,
        cancelable: true,
        repeat: !!m.repeat,
        shiftKey: !!m.shiftKey,
        ctrlKey: !!m.ctrlKey,
        altKey: !!m.altKey,
        metaKey: !!m.metaKey
      });
    } catch (e) {
      return;
    }
    try {
      Object.defineProperty(ev, 'keyCode', { get: () => m.keyCode || 0 });
      Object.defineProperty(ev, 'which', { get: () => m.keyCode || 0 });
    } catch (e) {}
    const target = document.activeElement || document.body || document.documentElement || document;
    if (target && target.dispatchEvent) target.dispatchEvent(ev);
  });
})();
)JS";

// 音量适配脚本（所有页面注入）：接收协议 v2 `volume` 消息（{volume:0..100, muted:bool}），
// 把音量/静音应用到页面里所有 <video>/<audio> 元素（包括之后动态添加的媒体元素）。
// 页面的静音属性被音量控制接管：volume<=0 或 muted=true 时静音；否则按 volume/100 播放。
constexpr wchar_t kVolumeBridgeScript[] = LR"JS(
(() => {
  const bridge = window.chrome && window.chrome.webview;
  if (!bridge || window.__lwpVolumeBridgeInstalled) return;
  window.__lwpVolumeBridgeInstalled = true;
  const state = { volume: 100, muted: false, active: false };
  function apply() {
    if (!state.active) return;
    const els = document.querySelectorAll('video, audio');
    const vol = Math.max(0, Math.min(1, state.volume / 100));
    const muted = state.muted || state.volume <= 0;
    for (let i = 0; i < els.length; i++) {
      try {
        els[i].muted = muted;
        els[i].volume = vol;
      } catch (e) {}
    }
  }
  bridge.addEventListener('message', (event) => {
    const m = event.data;
    if (!m || m.type !== 'volume') return;
    state.volume = Number(m.volume);
    if (!Number.isFinite(state.volume)) state.volume = 100;
    state.volume = Math.max(0, Math.min(100, state.volume));
    state.muted = !!m.muted;
    state.active = true;
    apply();
  });
  try {
    const mo = new MutationObserver(apply);
    const root = document.documentElement || document;
    if (root) mo.observe(root, { childList: true, subtree: true });
  } catch (e) {}
  document.addEventListener('play', apply, true);
  window.addEventListener('DOMContentLoaded', apply);
})();
)JS";

// 帧率限制脚本（所有页面注入，不依赖页面配合）：
// 背景：Canvas 动效壁纸在 rAF 里每帧整屏重绘，本机 165Hz 显示器上会以约 165fps 满速运行，
// 实测 CPU 可达 3~6 个核心、独显接近满载。这里包装 requestAnimationFrame，把回调节流到
// 宿主设定帧率上限（默认 30fps，0=不限）：只在需要时调度原生 rAF + 定时器（不保持高刷
// 原生 rAF 泵），传给页面回调的仍是原生 DOMHighResTimeStamp，dt 驱动的动画速度不受影响。
// 帧率由 host state.fpsLimit 下发（UI 设置界面可改），页面无需配合。
constexpr wchar_t kFrameLimitScript[] = LR"JS(
(() => {
  if (window.__lwpFrameLimitInstalled) return;
  window.__lwpFrameLimitInstalled = true;
  const rafOrig = window.requestAnimationFrame ? window.requestAnimationFrame.bind(window) : null;
  const cafOrig = window.cancelAnimationFrame ? window.cancelAnimationFrame.bind(window) : null;
  if (!rafOrig) return;
  const DEFAULT_FPS = 30;
  let fpsLimit = DEFAULT_FPS;
  let gateMs = 1000 / DEFAULT_FPS - 1;  // 允许 1ms 抖动；两次派发间隔 >= 32.33ms（约 30fps）
  let seq = 1;
  const pending = new Map();
  let rafHandle = 0;
  let timer = 0;
  let lastDispatch = -1e9;
  let hostPaused = false;
  function clearTimer() { if (timer) { clearTimeout(timer); timer = 0; } }
  function clearRaf() { if (rafHandle) { if (cafOrig) cafOrig(rafHandle); rafHandle = 0; } }
  function setFrameLimit(fps) {
    if (typeof fps !== 'number' || !isFinite(fps) || fps < 0) return;
    fpsLimit = fps;
    gateMs = fps > 0 ? Math.max(0, 1000 / fps - 1) : 0;
    if (timer) clearTimer();
    if (!hostPaused && pending.size > 0) scheduleWake();
  }
  function scheduleWake() {
    if (hostPaused || pending.size === 0 || rafHandle || timer) return;
    if (fpsLimit <= 0) {
      rafHandle = rafOrig(pump);
      return;
    }
    const remaining = gateMs - (performance.now() - lastDispatch);
    if (remaining <= 0) {
      rafHandle = rafOrig(pump);
      return;
    }
    timer = setTimeout(() => {
      timer = 0;
      if (!hostPaused && pending.size > 0 && !rafHandle) rafHandle = rafOrig(pump);
    }, Math.max(0, remaining - 1));
  }
  function pump(ts) {
    rafHandle = 0;
    if (hostPaused || pending.size === 0) return;
    if (fpsLimit > 0 && ts - lastDispatch < gateMs) {
      // 定时器唤醒后落在上一个 vsync 周期：再等一个刷新周期
      rafHandle = rafOrig(pump);
      return;
    }
    lastDispatch = ts;
    const ids = Array.from(pending.keys());
    for (let i = 0; i < ids.length; i++) {
      const id = ids[i];
      if (!pending.has(id)) continue;
      const cb = pending.get(id);
      pending.delete(id);
      try { cb(ts); } catch (e) { setTimeout(() => { throw e; }, 0); }
    }
    if (!hostPaused && pending.size > 0) scheduleWake();
  }
  window.requestAnimationFrame = function(cb) {
    if (typeof cb !== 'function') {
      throw new TypeError('requestAnimationFrame callback must be a function');
    }
    const id = seq++;
    pending.set(id, cb);
    scheduleWake();
    return id;
  };
  window.cancelAnimationFrame = function(id) {
    pending.delete(id);
    if (pending.size === 0) { clearTimer(); clearRaf(); }
  };
  // 宿主 state：paused=true 时冻结 rAF（不派发也不申请新合成帧）；fpsLimit 设置帧率上限
  try {
    if (window.chrome && window.chrome.webview && window.chrome.webview.addEventListener) {
      window.chrome.webview.addEventListener('message', (event) => {
        const m = event.data;
        if (m && typeof m === 'object' && m.type === 'state') {
          if (typeof m.paused === 'boolean') {
            hostPaused = m.paused;
            if (hostPaused) { clearTimer(); clearRaf(); }
            else { scheduleWake(); }
          }
          if (typeof m.fpsLimit === 'number') setFrameLimit(m.fpsLimit);
        }
      });
    }
  } catch (e) {}
})();
)JS";

// ---- 桌面鼠标点击穿透修复（WebView2 组合托管顶层窗口）----
//
// 现象：运行程序后把窗口全部最小化/显示桌面时，桌面右键菜单与图标点击/双击全部无响应。
// 根因：CreateCoreWebView2CompositionController 会在 WebView2 浏览器进程里创建一个顶层
//   Chrome_WidgetWin_1 窗口（WS_POPUP | WS_VISIBLE | WS_EX_LAYERED | WS_EX_NOACTIVATE |
//   WS_EX_TOOLWINDOW | WS_EX_NOREDIRECTIONBITMAP，尺寸铺满显示器），用来承载 DComp visual 树。
//   它落在 Progman/桌面图标层之上并且参与命中测试，桌面因此收不到鼠标点击。
// 修复：给该窗口加 WS_EX_TRANSPARENT，让系统鼠标命中穿透到下面的桌面/图标层；窗口本身不隐藏，
//   DComp 渲染（挂在宿主 overlay visual 上）不受影响。页面输入仍走 InputRouter → SendMouseInput，
//   不依赖系统鼠标命中这个窗口（也顺带避免未授权页面通过系统点击直接收到鼠标事件）。
// 识别：本进程直接子进程（WebView2 浏览器进程由宿主进程创建）拥有的、具有上述组合托管样式
//   特征的顶层 Chrome_WidgetWin_1 窗口；不会误改 UI 进程（父进程不同）或其他应用的 WebView2。

void CollectChildProcessIds(std::vector<DWORD>& pids)
{
    pids.clear();
    HANDLE snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snapshot == INVALID_HANDLE_VALUE)
    {
        return;
    }
    PROCESSENTRY32W entry = {};
    entry.dwSize = sizeof(entry);
    const DWORD self = GetCurrentProcessId();
    if (Process32FirstW(snapshot, &entry))
    {
        do
        {
            if (entry.th32ParentProcessID == self)
            {
                pids.push_back(entry.th32ProcessID);
            }
        } while (Process32NextW(snapshot, &entry));
    }
    CloseHandle(snapshot);
}

bool IsWebView2CompositionHostWindow(HWND hwnd)
{
    if (!hwnd || !IsWindowVisible(hwnd))
    {
        return false;
    }
    wchar_t className[64] = {};
    if (GetClassNameW(hwnd, className, 64) == 0 || wcscmp(className, L"Chrome_WidgetWin_1") != 0)
    {
        return false;
    }
    const LONG_PTR style = GetWindowLongPtrW(hwnd, GWL_STYLE);
    if ((style & WS_CHILD) != 0)
    {
        return false;
    }
    const LONG_PTR exStyle = GetWindowLongPtrW(hwnd, GWL_EXSTYLE);
    const LONG_PTR required = WS_EX_NOREDIRECTIONBITMAP | WS_EX_LAYERED | WS_EX_TOOLWINDOW |
                              WS_EX_NOACTIVATE;
    return (exStyle & required) == required;
}

struct ClickThroughSearch
{
    std::vector<DWORD> childPids;
    std::vector<HWND> windows;
};

BOOL CALLBACK EnumWebViewHostCandidates(HWND hwnd, LPARAM lp)
{
    auto* search = reinterpret_cast<ClickThroughSearch*>(lp);
    if (!IsWebView2CompositionHostWindow(hwnd))
    {
        return TRUE;
    }
    // 已穿透的跳过：看门狗周期巡检通常没有候选，不必创建进程快照
    if ((GetWindowLongPtrW(hwnd, GWL_EXSTYLE) & WS_EX_TRANSPARENT) != 0)
    {
        return TRUE;
    }
    search->windows.push_back(hwnd);
    return TRUE;
}

// 返回本次实际修改的窗口数量
int ApplyClickThroughToWebViewWindows()
{
    ClickThroughSearch search;
    EnumWindows(EnumWebViewHostCandidates, reinterpret_cast<LPARAM>(&search));
    if (search.windows.empty())
    {
        return 0;
    }
    CollectChildProcessIds(search.childPids);
    if (search.childPids.empty())
    {
        return 0;
    }
    int applied = 0;
    for (HWND hwnd : search.windows)
    {
        if (!IsWindow(hwnd))
        {
            continue;
        }
        DWORD pid = 0;
        GetWindowThreadProcessId(hwnd, &pid);
        if (std::find(search.childPids.begin(), search.childPids.end(), pid) ==
            search.childPids.end())
        {
            continue;  // 不是本进程创建的 WebView2 浏览器进程
        }
        const LONG_PTR exStyle = GetWindowLongPtrW(hwnd, GWL_EXSTYLE);
        if ((exStyle & WS_EX_TRANSPARENT) != 0)
        {
            continue;
        }
        SetWindowLongPtrW(hwnd, GWL_EXSTYLE, exStyle | WS_EX_TRANSPARENT);
        ++applied;
    }
    return applied;
}

// 暂停时是否允许隐藏页面并 TrySuspend 挂起 WebView2：
// 仅在锁屏（桌面不可见）时使用；全屏/最大化暂停或用户/电池暂停时壁纸仍可能可见，
// 只冻结 rAF / 调低内存目标，不隐藏页面以免露出下层桌面。
bool AllowSuspendForPauseReasons(std::string_view reason)
{
    return reason.find("locked") != std::string_view::npos;
}

// 设置 WebView2 内存目标级别（Low 会在性能与内存间偏向内存；不隐藏内容）
void SetMemoryTargetLevel(COREWEBVIEW2_MEMORY_USAGE_TARGET_LEVEL level,
                          ICoreWebView2* webview)
{
    if (!webview)
    {
        return;
    }
    Microsoft::WRL::ComPtr<ICoreWebView2_19> webview19;
    if (SUCCEEDED(webview->QueryInterface(IID_PPV_ARGS(&webview19))) && webview19)
    {
        webview19->put_MemoryUsageTargetLevel(level);
    }
}

}  // namespace

WebPlayer::~WebPlayer()
{
    Shutdown();
}

// 启动：只创建一次 WebView2 环境（浏览器进程在这一步起来）。
// 异步回调里拿到环境后，把先到达的 Attach 条目补发控制器创建。
bool WebPlayer::Start(const core::WallpaperPackage& package)
{
    if (envRequested_)
    {
        return true;  // 幂等：环境只需要创建一次
    }
    // 包加载阶段已校验 root/entry 非空且入口文件存在；这里再兜底一次
    const std::wstring assetDir = package.root.wstring();
    const std::wstring entryPage = package.entry;
    if (assetDir.empty() || entryPage.empty())
    {
        return false;
    }
    assetDir_ = assetDir;
    entryPage_ = entryPage;
    // Step 4 权限模型：全部来自壁纸包 manifest 的 permissions（默认全部拒绝）
    pointerAllowed_ = package.HasPermission(L"pointer");
    keyboardAllowed_ = package.HasPermission(L"keyboard");
    microphoneAllowed_ = package.HasPermission(L"microphone");
    networkAllowed_ = package.HasPermission(L"network");
    systemAudioAllowed_ = package.HasPermission(L"system-audio");
    hasVolume_ = false;
    volume_ = 100;
    muted_ = false;

    const std::wstring userDataFolder = WebViewUserDataFolder();

    // 可选的环境选项：允许非静音视频也自动播放（当前页面已 muted，作为保险；
    // 不传 options 用默认值也可以工作）
    Microsoft::WRL::ComPtr<CoreWebView2EnvironmentOptions> options =
        Microsoft::WRL::Make<CoreWebView2EnvironmentOptions>();
    if (options)
    {
        // --disable-features=msSmartScreenProtection：本地虚拟主机（wallpaper.local）
        // 也会被 SmartScreen 导航节流做在线检查，网络不可达时每次导航固定卡约 2 秒；
        // 壁纸内容全部来自本地包，关闭该检查让页面立即显示。
        options->put_AdditionalBrowserArguments(
            L"--autoplay-policy=no-user-gesture-required "
            L"--disable-features=msSmartScreenProtection");
    }

    envRequested_ = true;
    // 发起环境创建：完成后回调在 UI 线程执行
    const HRESULT hr = CreateCoreWebView2EnvironmentWithOptions(
        nullptr,  // browserExecutableFolder：nullptr = 使用系统安装的 WebView2 Runtime
        userDataFolder.c_str(),
        options.Get(),
        Microsoft::WRL::Callback<ICoreWebView2CreateCoreWebView2EnvironmentCompletedHandler>(
            [this](HRESULT result, ICoreWebView2Environment* createdEnv) -> HRESULT {
                if (FAILED(result) || !createdEnv)
                {
                    envReady_ = false;
                    envFailed_ = true;
                    log::Error("WebView2 环境创建失败：hr=0x{:08X}，视频壁纸不可用（演示动画兜底）",
                               static_cast<unsigned>(result));
                    return S_OK;
                }
                env_ = createdEnv;  // ComPtr 赋值 = AddRef
                envReady_ = true;
                envFailed_ = false;
                log::Info("WebView2 环境就绪");
                CreateControllersWhenReady();  // 补发之前 Attach 进来的显示器
                return S_OK;
            })
            .Get());
    if (FAILED(hr))
    {
        // 同步调用就失败（比如 Runtime 不存在/参数错误）
        envRequested_ = false;
        envFailed_ = true;
        log::Error("发起 WebView2 环境创建失败：hr=0x{:08X}", static_cast<unsigned>(hr));
        return false;
    }
    return true;
}

void WebPlayer::Shutdown()
{
    DetachAll();     // 先关闭所有控制器（断开 visual/关闭 webview）
    env_.Reset();
    envRequested_ = false;
    envReady_ = false;
    envFailed_ = false;
    assetDir_.clear();
    entryPage_.clear();
    paused_ = false;
    hasVolume_ = false;
    volume_ = 100;
    muted_ = false;
}

// 为某台显示器登记一条记录，并在环境就绪时发起控制器创建（异步）。
void WebPlayer::Attach(const DisplayTarget& target)
{
    const std::size_t displayIndex = target.displayIndex;
    HWND hwnd = target.hwnd;
    const RECT& monitorRect = target.monitorRect;
    IDCompositionVisual* rootVisual = target.overlayVisual;
    IDCompositionDevice* dcomp = target.dcomp;
    if (!hwnd || !rootVisual || !dcomp)
    {
        return;
    }

    // 同一显示器重复 Attach：先关闭旧条目
    for (auto it = entries_.begin(); it != entries_.end(); ++it)
    {
        if ((*it)->index == displayIndex)
        {
            CloseEntry(**it);
            entries_.erase(it);
            break;
        }
    }

    auto entry = std::make_unique<DisplayEntry>();
    entry->index = displayIndex;
    entry->hwnd = hwnd;
    entry->rect = monitorRect;
    entry->rootVisual = rootVisual;  // ComPtr 赋值会 AddRef
    entry->dcomp = dcomp;
    entries_.push_back(std::move(entry));

    DisplayEntry& ref = *entries_.back();
    if (envReady_)
    {
        CreateController(ref);
    }
    else if (envFailed_)
    {
        log::Warn("WebView2 环境不可用，显示器 {} 保持演示动画兜底", displayIndex);
    }
    // 环境还在创建中：等 Start 的环境回调里 CreateControllersWhenReady() 补发
}

// 卸载所有显示器的控制器（宿主重建/销毁前）。WebView2 环境保留，重建后可快速复用。
void WebPlayer::DetachAll()
{
    for (auto& entry : entries_)
    {
        CloseEntry(*entry);
    }
    entries_.clear();
    activeCount_ = 0;
}

WebPlayer::DisplayEntry* WebPlayer::FindEntry(std::size_t displayIndex)
{
    for (auto& entry : entries_)
    {
        if (entry->index == displayIndex)
        {
            return entry.get();
        }
    }
    return nullptr;
}

void WebPlayer::CreateControllersWhenReady()
{
    if (!envReady_)
    {
        return;
    }
    // 只给“还没发起过创建”的条目补发；已发起/已关闭的跳过
    for (auto& entry : entries_)
    {
        if (!entry->controllerRequested && !entry->controller && entry->rootVisual && entry->dcomp)
        {
            CreateController(*entry);
        }
    }
}

// 发起 CompositionController 创建。真正拿到对象是在 OnControllerCreated 回调里。
void WebPlayer::CreateController(DisplayEntry& entry)
{
    if (!env_ || entry.controllerRequested || !entry.hwnd || !IsWindow(entry.hwnd))
    {
        return;
    }

    // composition hosting 的创建接口在 Environment3 扩展接口上
    Microsoft::WRL::ComPtr<ICoreWebView2Environment3> env3;
    HRESULT hr = env_.As(&env3);
    if (FAILED(hr) || !env3)
    {
        log::Error("WebView2 环境不支持 composition hosting：hr=0x{:08X}",
                   static_cast<unsigned>(hr));
        return;
    }

    entry.controllerRequested = true;
    const std::size_t index = entry.index;  // 回调里不捕获 entry 指针，只带 index
    hr = env3->CreateCoreWebView2CompositionController(
        entry.hwnd,  // parentWindow：仅用于关联窗口/坐标/生命周期，不会创建子 HWND
        Microsoft::WRL::Callback<ICoreWebView2CreateCoreWebView2CompositionControllerCompletedHandler>(
            [this, index](HRESULT result, ICoreWebView2CompositionController* comp) -> HRESULT {
                if (FAILED(result) || !comp)
                {
                    log::Error("创建 WebView2 CompositionController 失败：display={} hr=0x{:08X}",
                               index, static_cast<unsigned>(result));
                    return S_OK;
                }
                OnControllerCreated(index, comp);
                return S_OK;
            })
            .Get());
    if (FAILED(hr))
    {
        entry.controllerRequested = false;
        log::Error("发起 WebView2 CompositionController 创建失败：display={} hr=0x{:08X}",
                   index, static_cast<unsigned>(hr));
    }
}

// 控制器创建完成后的“装配”流程（全部在 UI 线程执行）：
//   1) 取通用 ICoreWebView2Controller 接口（Bounds/IsVisible/Close 在它上面）
//   2) 把 WebView2 的 visual 树挂到我们的 overlay visual（RootVisualTarget）
//   3) 在同一 DComp 设备上 Commit，让挂载生效
//   4) 设置 Bounds（物理像素）并显示
//   5) 取 ICoreWebView2，配置虚拟主机映射、事件，最后 Navigate 到 index.html
void WebPlayer::OnControllerCreated(std::size_t displayIndex,
                                    ICoreWebView2CompositionController* comp)
{
    DisplayEntry* entry = FindEntry(displayIndex);
    if (!entry)
    {
        // 控制器回来之前显示器已被卸载（DetachAll/重建）：
        // 直接从 comp QI 出 controller 并 Close，避免泄漏一个孤儿控制器。
        Microsoft::WRL::ComPtr<ICoreWebView2Controller> orphan;
        if (SUCCEEDED(comp->QueryInterface(IID_PPV_ARGS(&orphan))) && orphan)
        {
            orphan->Close();
        }
        return;
    }

    entry->compController = comp;
    // CompositionController 对象同时实现了 ICoreWebView2Controller（文档明确保证），QI 出来用
    HRESULT hr = entry->compController.As(&entry->controller);
    if (FAILED(hr) || !entry->controller)
    {
        log::Error("获取 ICoreWebView2Controller 失败：display={} hr=0x{:08X}",
                   displayIndex, static_cast<unsigned>(hr));
        CloseEntry(*entry);
        return;
    }

    // （1）绑定 RootVisualTarget：WebView2 会把自己的 visual 树接到这个 visual 下面。
    //     这个 visual 是 RenderHost 创建的空 overlay visual，位于演示动画 visual 之上，
    //     因此视频页面天然盖住演示动画，同时仍在我们的 DComp visual 树里面。
    hr = entry->compController->put_RootVisualTarget(entry->rootVisual.Get());
    if (FAILED(hr))
    {
        log::Error("WebView2 put_RootVisualTarget 失败：display={} hr=0x{:08X}",
                   displayIndex, static_cast<unsigned>(hr));
        CloseEntry(*entry);
        return;
    }

    // （2）visual 树改动必须在宿主 DComp 设备上 Commit 才会合成到屏幕
    const HRESULT commitHr = entry->dcomp->Commit();
    if (FAILED(commitHr))
    {
        log::Error("WebView2 绑定后 DComp Commit 失败：display={} hr=0x{:08X}",
                   displayIndex, static_cast<unsigned>(commitHr));
        CloseEntry(*entry);
        return;
    }

    // （3）Bounds 按显示器物理像素设置（进程已 Per-Monitor V2 DPI 感知），
    //     让网页视口正好铺满这台显示器；IsVisible 让 WebView2 开始渲染。
    const RECT bounds = {
        0, 0,
        entry->rect.right - entry->rect.left,
        entry->rect.bottom - entry->rect.top,
    };
    hr = entry->controller->put_Bounds(bounds);
    if (FAILED(hr))
    {
        log::Error("WebView2 put_Bounds 失败：display={} hr=0x{:08X}",
                   displayIndex, static_cast<unsigned>(hr));
    }
    entry->controller->put_IsVisible(TRUE);

    // （4）拿 CoreWebView2（网页对象）：后面事件、设置、导航都在它上面操作
    hr = entry->controller->get_CoreWebView2(&entry->webview);
    if (FAILED(hr) || !entry->webview)
    {
        log::Error("WebView2 get_CoreWebView2 失败：display={} hr=0x{:08X}",
                   displayIndex, static_cast<unsigned>(hr));
        CloseEntry(*entry);
        return;
    }

    // （5）虚拟主机映射：assetDir_ 目录映射成 https://wallpaper.local/
    //     该接口在 ICoreWebView2_3 扩展接口上，需要先 QI。
    Microsoft::WRL::ComPtr<ICoreWebView2_3> webview3;
    hr = entry->webview.As(&webview3);
    if (FAILED(hr) || !webview3)
    {
        log::Error("获取 ICoreWebView2_3 失败：display={} hr=0x{:08X}",
                   displayIndex, static_cast<unsigned>(hr));
        CloseEntry(*entry);
        return;
    }
    hr = webview3->SetVirtualHostNameToFolderMapping(
        L"wallpaper.local", assetDir_.c_str(), COREWEBVIEW2_HOST_RESOURCE_ACCESS_KIND_ALLOW);
    if (FAILED(hr))
    {
        log::Error("WebView2 虚拟主机映射失败：display={} hr=0x{:08X}",
                   displayIndex, static_cast<unsigned>(hr));
        CloseEntry(*entry);
        return;
    }

    // （6）WebMessageReceived：接收 JS 通过 chrome.webview.postMessage 发来的消息。
    //     参数 get_WebMessageAsJson 返回一段 JSON 字符串（LPWSTR，需 CoTaskMemFree 释放）；
    //     内容由 OnWebMessage 解析（当前支持 ready / state / error 三种 type）。
    const HRESULT msgEvHr = entry->webview->add_WebMessageReceived(
        Microsoft::WRL::Callback<ICoreWebView2WebMessageReceivedEventHandler>(
            [this, displayIndex](ICoreWebView2*,
                                 ICoreWebView2WebMessageReceivedEventArgs* args) -> HRESULT {
                LPWSTR rawJson = nullptr;
                if (args && SUCCEEDED(args->get_WebMessageAsJson(&rawJson)) && rawJson)
                {
                    const std::string json = WideToUtf8(rawJson);
                    CoTaskMemFree(rawJson);
                    OnWebMessage(displayIndex, json);
                }
                return S_OK;
            })
            .Get(),
        &entry->webMessageToken);

    // （7）NavigationCompleted：页面加载完成后回调。
    //     成功 → SetEntryActive(true)：App 的 16ms 渲染定时器会跳过底层演示动画 Present；
    //     失败 → active=false：底层演示动画继续/恢复显示。
    const HRESULT navEvHr = entry->webview->add_NavigationCompleted(
        Microsoft::WRL::Callback<ICoreWebView2NavigationCompletedEventHandler>(
            [this, displayIndex](ICoreWebView2*,
                                 ICoreWebView2NavigationCompletedEventArgs* args) -> HRESULT {
                BOOL success = FALSE;
                if (args)
                {
                    args->get_IsSuccess(&success);
                }
                if (DisplayEntry* e = FindEntry(displayIndex))
                {
                    if (success != FALSE)
                    {
                        SetEntryActive(*e, true);
                        EnsureBrowserWindowClickThrough();
                        if (e->ready && paused_ && AllowSuspendForPauseReasons(pauseReasons_))
                        {
                            // 页面已加载且当前处于遮挡暂停：隐藏并挂起 WebView2 节内存
                            SetEntrySuspended(*e, true);
                        }
                    }
                    else if (!e->active)
                    {
                        SetEntryActive(*e, false);  // 首次导航失败：保持演示动画兜底
                    }
                    // 页面已活跃时，被安全策略取消的外链导航等失败不应把内容判为不可用
                }
                log::Info("WebView2 页面加载完成：display={} isSuccess={}",
                          displayIndex, success != FALSE);
                return S_OK;
            })
            .Get(),
        &entry->navToken);  // 保存令牌，CloseEntry 时 remove 掉事件订阅

    // （8）ProcessFailed：浏览器/渲染进程崩溃等异常。MVP 阶段不自动重建控制器，
    //     标记 active=false，让底层演示动画恢复显示（日志记录错误原因）。
    const HRESULT failEvHr = entry->webview->add_ProcessFailed(
        Microsoft::WRL::Callback<ICoreWebView2ProcessFailedEventHandler>(
            [this, displayIndex](ICoreWebView2*,
                                 ICoreWebView2ProcessFailedEventArgs* args) -> HRESULT {
                COREWEBVIEW2_PROCESS_FAILED_KIND kind =
                    COREWEBVIEW2_PROCESS_FAILED_KIND_BROWSER_PROCESS_EXITED;
                if (args)
                {
                    args->get_ProcessFailedKind(&kind);
                }
                log::Error("WebView2 进程异常：display={} kind={}，回退演示动画",
                           displayIndex, static_cast<int>(kind));
                if (DisplayEntry* e = FindEntry(displayIndex))
                {
                    SetEntryActive(*e, false);
                }
                return S_OK;
            })
            .Get(),
        &entry->processFailedToken);

    // （8b）CursorChanged：页面光标形状变化（例如按钮上的手型）。
    //      桌面 Shell 拥有实际命中窗口，光标并非 WebView2 直接控制；这里尽力调用
    //      SetCursor 跟随页面光标，每个显示器只记一次日志避免刷屏。
    const HRESULT cursorEvHr = entry->compController->add_CursorChanged(
        Microsoft::WRL::Callback<ICoreWebView2CursorChangedEventHandler>(
            [this, displayIndex](ICoreWebView2CompositionController* sender, IUnknown*) -> HRESULT {
                HCURSOR cursor = nullptr;
                if (sender && SUCCEEDED(sender->get_Cursor(&cursor)) && cursor)
                {
                    SetCursor(cursor);
                    if (DisplayEntry* e = FindEntry(displayIndex); e && !e->cursorLogged)
                    {
                        e->cursorLogged = true;
                        log::Info("WebView2 光标变化：display={}（CursorChanged 已收到）",
                                  displayIndex);
                    }
                }
                return S_OK;
            })
            .Get(),
        &entry->cursorToken);
    log::Info("WebView2 事件注册：display={} navHr=0x{:08X} failHr=0x{:08X} msgHr=0x{:08X} "
              "cursorHr=0x{:08X}",
              displayIndex, static_cast<unsigned>(navEvHr), static_cast<unsigned>(failEvHr),
              static_cast<unsigned>(msgEvHr), static_cast<unsigned>(cursorEvHr));

    // ---- Step 4：权限模型与安全策略（壁纸页面视为不可信内容）----
    // 1) WebView2 设置：关闭上下文菜单 / DevTools / 脚本对话框 / 状态栏 / 缩放（保留 WebMessage）
    Microsoft::WRL::ComPtr<ICoreWebView2Settings> webSettings;
    if (SUCCEEDED(entry->webview->get_Settings(&webSettings)) && webSettings)
    {
        webSettings->put_AreDefaultScriptDialogsEnabled(FALSE);
        webSettings->put_IsStatusBarEnabled(FALSE);
        webSettings->put_AreDevToolsEnabled(FALSE);
        webSettings->put_AreDefaultContextMenusEnabled(FALSE);
        webSettings->put_IsZoomControlEnabled(FALSE);
    }

    EventRegistrationToken securityToken = {};

    // 2) 顶层导航：只允许 https://wallpaper.local/ 内；外链导航默认拒绝（network 权限不放开顶层导航）
    entry->webview->add_NavigationStarting(
        Microsoft::WRL::Callback<ICoreWebView2NavigationStartingEventHandler>(
            [this, displayIndex](ICoreWebView2*,
                                 ICoreWebView2NavigationStartingEventArgs* args) -> HRESULT {
                if (!args)
                {
                    return S_OK;
                }
                LPWSTR rawUri = nullptr;
                std::wstring uri;
                if (SUCCEEDED(args->get_Uri(&rawUri)) && rawUri)
                {
                    uri = rawUri;
                    CoTaskMemFree(rawUri);
                }
                if (!IsWallpaperLocalUri(uri))
                {
                    args->put_Cancel(TRUE);
                    if (DisplayEntry* e = FindEntry(displayIndex);
                        e && !e->blockedNavLogged)
                    {
                        e->blockedNavLogged = true;
                        log::Warn("WebView2 阻止外部导航：display={} uri={}（安全策略：默认拒绝）",
                                  displayIndex, WideToUtf8(uri));
                    }
                }
                return S_OK;
            })
            .Get(),
        &securityToken);

    // 3) 新窗口（window.open / target=_blank）一律拒绝
    entry->webview->add_NewWindowRequested(
        Microsoft::WRL::Callback<ICoreWebView2NewWindowRequestedEventHandler>(
            [this, displayIndex](ICoreWebView2*,
                                 ICoreWebView2NewWindowRequestedEventArgs* args) -> HRESULT {
                if (!args)
                {
                    return S_OK;
                }
                LPWSTR rawUri = nullptr;
                std::wstring uri;
                if (SUCCEEDED(args->get_Uri(&rawUri)) && rawUri)
                {
                    uri = rawUri;
                    CoTaskMemFree(rawUri);
                }
                args->put_Handled(TRUE);  // 拒绝创建新窗口
                if (DisplayEntry* e = FindEntry(displayIndex); e && !e->blockedWindowLogged)
                {
                    e->blockedWindowLogged = true;
                    log::Warn("WebView2 阻止新窗口请求：display={} uri={}（安全策略：默认拒绝）",
                              displayIndex, WideToUtf8(uri));
                }
                return S_OK;
            })
            .Get(),
        &securityToken);

    // 4) 权限请求（麦克风等）：默认拒绝；仅虚拟主机来源 + manifest 对应权限时允许
    entry->webview->add_PermissionRequested(
        Microsoft::WRL::Callback<ICoreWebView2PermissionRequestedEventHandler>(
            [this, displayIndex](ICoreWebView2*,
                                 ICoreWebView2PermissionRequestedEventArgs* args) -> HRESULT {
                if (!args)
                {
                    return S_OK;
                }
                COREWEBVIEW2_PERMISSION_KIND kind =
                    COREWEBVIEW2_PERMISSION_KIND_UNKNOWN_PERMISSION;
                args->get_PermissionKind(&kind);
                LPWSTR rawUri = nullptr;
                std::wstring uri;
                if (SUCCEEDED(args->get_Uri(&rawUri)) && rawUri)
                {
                    uri = rawUri;
                    CoTaskMemFree(rawUri);
                }
                const bool fromWallpaperHost = IsWallpaperLocalUri(uri);
                bool allow = false;
                std::string source;
                if (kind == COREWEBVIEW2_PERMISSION_KIND_MICROPHONE)
                {
                    if (!fromWallpaperHost)
                    {
                        source = "来源不是 https://wallpaper.local/，一律拒绝";
                    }
                    else if (!microphoneAllowed_)
                    {
                        source = "wallpaper.json permissions 未声明 microphone，默认拒绝";
                    }
                    else
                    {
                        allow = true;
                        source = "wallpaper.json permissions 含 microphone，且来源为虚拟主机";
                    }
                }
                else if (kind == COREWEBVIEW2_PERMISSION_KIND_LOCAL_NETWORK ||
                         kind == COREWEBVIEW2_PERMISSION_KIND_LOOPBACK_NETWORK)
                {
                    if (!fromWallpaperHost)
                    {
                        source = "来源不是 https://wallpaper.local/，一律拒绝";
                    }
                    else if (!networkAllowed_)
                    {
                        source = "wallpaper.json permissions 未声明 network，默认拒绝";
                    }
                    else
                    {
                        allow = true;
                        source = "wallpaper.json permissions 含 network，且来源为虚拟主机";
                    }
                }
                else
                {
                    source = "非麦克风/网络类权限默认拒绝";
                }
                args->put_State(allow ? COREWEBVIEW2_PERMISSION_STATE_ALLOW
                                      : COREWEBVIEW2_PERMISSION_STATE_DENY);
                // 不写入浏览器配置档：权限始终以每次运行的 manifest 为准（撤销权限立即生效）
                Microsoft::WRL::ComPtr<ICoreWebView2PermissionRequestedEventArgs3> args3;
                if (SUCCEEDED(args->QueryInterface(IID_PPV_ARGS(&args3))) && args3)
                {
                    args3->put_SavesInProfile(FALSE);
                }
                if (allow)
                {
                    log::Info("WebView2 权限请求：display={} kind={} uri={} → 允许（授权来源：{}）",
                              displayIndex, PermissionKindName(kind), WideToUtf8(uri), source);
                }
                else
                {
                    log::Warn("WebView2 权限请求：display={} kind={} uri={} → 拒绝（{}）",
                              displayIndex, PermissionKindName(kind), WideToUtf8(uri), source);
                }
                return S_OK;
            })
            .Get(),
        &securityToken);

    // 5) 下载：一律取消（安全策略默认拒绝）
    Microsoft::WRL::ComPtr<ICoreWebView2_4> webview4;
    if (SUCCEEDED(entry->webview.As(&webview4)) && webview4)
    {
        webview4->add_DownloadStarting(
            Microsoft::WRL::Callback<ICoreWebView2DownloadStartingEventHandler>(
                [this, displayIndex](ICoreWebView2*,
                                     ICoreWebView2DownloadStartingEventArgs* args) -> HRESULT {
                    if (!args)
                    {
                        return S_OK;
                    }
                    args->put_Cancel(TRUE);
                    if (DisplayEntry* e = FindEntry(displayIndex);
                        e && !e->blockedDownloadLogged)
                    {
                        e->blockedDownloadLogged = true;
                        log::Warn("WebView2 阻止下载请求：display={}（安全策略：默认拒绝）",
                                  displayIndex);
                    }
                    return S_OK;
                })
                .Get(),
            &securityToken);
    }

    // 6) 外部网络请求：虚拟主机/本地内联资源始终允许；其他 http/https/ws/wss 需 network 权限，
    //    否则拦截（返回 403），避免不可信壁纸页面访问外部网络。
    if (SUCCEEDED(entry->webview->AddWebResourceRequestedFilter(
            L"*", COREWEBVIEW2_WEB_RESOURCE_CONTEXT_ALL)))
    {
        entry->webview->add_WebResourceRequested(
            Microsoft::WRL::Callback<ICoreWebView2WebResourceRequestedEventHandler>(
                [this, displayIndex](ICoreWebView2*,
                                     ICoreWebView2WebResourceRequestedEventArgs* args) -> HRESULT {
                    if (!args)
                    {
                        return S_OK;
                    }
                    Microsoft::WRL::ComPtr<ICoreWebView2WebResourceRequest> request;
                    if (FAILED(args->get_Request(&request)) || !request)
                    {
                        return S_OK;
                    }
                    LPWSTR rawUri = nullptr;
                    std::wstring uri;
                    if (SUCCEEDED(request->get_Uri(&rawUri)) && rawUri)
                    {
                        uri = rawUri;
                        CoTaskMemFree(rawUri);
                    }
                    if (IsWallpaperLocalUri(uri) || !IsNetworkSchemeUri(uri))
                    {
                        return S_OK;  // 虚拟主机资源与 data/blob/about 等内联资源
                    }
                    if (networkAllowed_)
                    {
                        return S_OK;  // manifest 授予 network 权限：允许外部网络访问
                    }
                    if (DisplayEntry* e = FindEntry(displayIndex);
                        e && !e->blockedNetworkLogged)
                    {
                        e->blockedNetworkLogged = true;
                        log::Warn("WebView2 阻止外部网络请求：display={} uri={}"
                                  "（安全策略：未授予 network 权限）",
                                  displayIndex, WideToUtf8(uri));
                    }
                    if (env_)
                    {
                        Microsoft::WRL::ComPtr<ICoreWebView2WebResourceResponse> response;
                        if (SUCCEEDED(env_->CreateWebResourceResponse(
                                nullptr, 403, L"Blocked", L"", &response)) &&
                            response)
                        {
                            args->put_Response(response.Get());
                        }
                    }
                    return S_OK;
                })
                .Get(),
            &securityToken);
    }

    // 6b) 音量适配脚本：所有页面注入（把协议 v2 volume 消息应用到页面媒体元素）
    {
        const HRESULT volumeScriptHr = entry->webview->AddScriptToExecuteOnDocumentCreated(
            kVolumeBridgeScript,
            Microsoft::WRL::Callback<
                ICoreWebView2AddScriptToExecuteOnDocumentCreatedCompletedHandler>(
                [displayIndex](HRESULT result, LPCWSTR) -> HRESULT {
                    if (FAILED(result))
                    {
                        log::Warn("WebView2 注入音量适配脚本失败：display={} hr=0x{:08X}",
                                  displayIndex, static_cast<unsigned>(result));
                    }
                    return S_OK;
                })
                .Get());
        if (FAILED(volumeScriptHr))
        {
            log::Warn("WebView2 注册音量适配脚本失败：display={} hr=0x{:08X}",
                      displayIndex, static_cast<unsigned>(volumeScriptHr));
        }
    }

    // 6c) 帧率限制脚本：所有页面注入，按 state.fpsLimit 把 rAF 动画节流（默认 30fps，抑制 165Hz 满速重绘）
    {
        const HRESULT limitScriptHr = entry->webview->AddScriptToExecuteOnDocumentCreated(
            kFrameLimitScript,
            Microsoft::WRL::Callback<
                ICoreWebView2AddScriptToExecuteOnDocumentCreatedCompletedHandler>(
                [displayIndex](HRESULT result, LPCWSTR) -> HRESULT {
                    if (FAILED(result))
                    {
                        log::Warn("WebView2 注入帧率限制脚本失败：display={} hr=0x{:08X}",
                                  displayIndex, static_cast<unsigned>(result));
                    }
                    return S_OK;
                })
                .Get());
        if (FAILED(limitScriptHr))
        {
            log::Warn("WebView2 注册帧率限制脚本失败：display={} hr=0x{:08X}",
                      displayIndex, static_cast<unsigned>(limitScriptHr));
        }
    }

    // 7) 键盘权限：注入适配脚本（仅把协议 v2 `key` 消息合成为 DOM KeyboardEvent；不提供额外能力）
    if (keyboardAllowed_)
    {
        const HRESULT scriptHr = entry->webview->AddScriptToExecuteOnDocumentCreated(
            kKeyboardBridgeScript,
            Microsoft::WRL::Callback<
                ICoreWebView2AddScriptToExecuteOnDocumentCreatedCompletedHandler>(
                [displayIndex](HRESULT result, LPCWSTR) -> HRESULT {
                    if (FAILED(result))
                    {
                        log::Warn("WebView2 注入键盘适配脚本失败：display={} hr=0x{:08X}",
                                  displayIndex, static_cast<unsigned>(result));
                    }
                    return S_OK;
                })
                .Get());
        if (FAILED(scriptHr))
        {
            log::Warn("WebView2 注册键盘适配脚本失败：display={} hr=0x{:08X}", displayIndex,
                      static_cast<unsigned>(scriptHr));
        }
    }

    log::Info("WebView2 安全策略与权限：display={} pointer={} keyboard={} microphone={} "
              "network={} system-audio={}（来源：wallpaper.json permissions；外链导航/弹窗/下载默认拒绝）",
              displayIndex, pointerAllowed_, keyboardAllowed_, microphoneAllowed_, networkAllowed_,
              systemAudioAllowed_);

    // （9）开始导航到映射后的壁纸页面（entryPage_ 由调用方指定，如 index.html 或 black-hole.html）
    const std::wstring url = L"https://wallpaper.local/" + EncodeUrlPath(entryPage_);
    const HRESULT navHr = entry->webview->Navigate(url.c_str());
    log::Info("WebView2 发起导航：display={} url={} hr=0x{:08X}", displayIndex,
              WideToUtf8(url), static_cast<unsigned>(navHr));

    // （10）让 WebView2 浏览器进程创建的顶层托管窗口鼠标穿透（不遮挡桌面图标/右键菜单）
    EnsureBrowserWindowClickThrough();
}

// 宿主输入路由（Step 2）：InputRouter 把全局鼠标事件归一化为“显示器局部物理像素坐标”，
// 这里转换成 WebView2 的 SendMouseInput 调用。坐标正好等于 put_Bounds 设置的客户区
// （左上角 0,0），所以可以直接作为 POINT 传入。
//   - MOVE / LEFT/RIGHT/MIDDLE DOWN/UP / WHEEL / LEAVE 一一映射到 COREWEBVIEW2_MOUSE_EVENT_KIND；
//   - virtualKeys 带上当前按下的鼠标键与 Shift/Ctrl（WebView2 的 VIRTUAL_KEYS 没有 Alt 位）；
//   - 键盘事件（KeyDown/KeyUp）留给 Step 4。
void WebPlayer::OnInput(const InputEvent& event)
{
    // Step 4：键盘事件以协议 v2 `key` 消息广播给所有已授权页面（不绑定具体显示器）。
    // 安全要求：这里不记录任何按键内容日志（发送失败也只记错误码）。
    if (event.type == InputEvent::Type::KeyDown || event.type == InputEvent::Type::KeyUp)
    {
        if (!keyboardAllowed_ || paused_)
        {
            return;
        }
        const std::wstring json = BuildKeyMessage(event);
        for (auto& keyEntry : entries_)
        {
            if (!keyEntry->ready || !keyEntry->webview)
            {
                continue;
            }
            const HRESULT hr = keyEntry->webview->PostWebMessageAsJson(json.c_str());
            if (FAILED(hr) && !keyEntry->keyboardFailLogged)
            {
                keyEntry->keyboardFailLogged = true;
                log::Error("宿主事件发送失败：display={} key hr=0x{:08X}", keyEntry->index,
                           static_cast<unsigned>(hr));
            }
        }
        return;
    }

    DisplayEntry* entry = FindEntry(event.displayIndex);
    if (!entry || !entry->compController)
    {
        return;
    }
    // 暂停时 InputRouter 已不转发新事件；这里只允许 LEAVE 通过，让页面清除悬停状态
    if (paused_ && event.type != InputEvent::Type::Leave)
    {
        return;
    }

    COREWEBVIEW2_MOUSE_EVENT_KIND kind = COREWEBVIEW2_MOUSE_EVENT_KIND_MOVE;
    UINT32 mouseData = 0;
    switch (event.type)
    {
    case InputEvent::Type::MouseMove:
        kind = COREWEBVIEW2_MOUSE_EVENT_KIND_MOVE;
        break;
    case InputEvent::Type::MouseDown:
        if (event.button == 1)
        {
            kind = COREWEBVIEW2_MOUSE_EVENT_KIND_RIGHT_BUTTON_DOWN;
        }
        else if (event.button == 2)
        {
            kind = COREWEBVIEW2_MOUSE_EVENT_KIND_MIDDLE_BUTTON_DOWN;
        }
        else
        {
            kind = COREWEBVIEW2_MOUSE_EVENT_KIND_LEFT_BUTTON_DOWN;
        }
        break;
    case InputEvent::Type::MouseUp:
        if (event.button == 1)
        {
            kind = COREWEBVIEW2_MOUSE_EVENT_KIND_RIGHT_BUTTON_UP;
        }
        else if (event.button == 2)
        {
            kind = COREWEBVIEW2_MOUSE_EVENT_KIND_MIDDLE_BUTTON_UP;
        }
        else
        {
            kind = COREWEBVIEW2_MOUSE_EVENT_KIND_LEFT_BUTTON_UP;
        }
        break;
    case InputEvent::Type::Wheel:
        kind = COREWEBVIEW2_MOUSE_EVENT_KIND_WHEEL;
        // mouseData 按有符号 32 位解释（WM_MOUSEWHEEL 语义：120 为一格）
        mouseData = static_cast<UINT32>(static_cast<INT32>(event.wheelDelta));
        break;
    case InputEvent::Type::Leave:
        kind = COREWEBVIEW2_MOUSE_EVENT_KIND_LEAVE;
        break;
    default:
        return;  // 键盘事件 Step 4 再接入
    }

    COREWEBVIEW2_MOUSE_EVENT_VIRTUAL_KEYS virtualKeys = COREWEBVIEW2_MOUSE_EVENT_VIRTUAL_KEYS_NONE;
    if (event.mouseButtons & input_flags::kMouseButtonLeft)
    {
        virtualKeys |= COREWEBVIEW2_MOUSE_EVENT_VIRTUAL_KEYS_LEFT_BUTTON;
    }
    if (event.mouseButtons & input_flags::kMouseButtonRight)
    {
        virtualKeys |= COREWEBVIEW2_MOUSE_EVENT_VIRTUAL_KEYS_RIGHT_BUTTON;
    }
    if (event.mouseButtons & input_flags::kMouseButtonMiddle)
    {
        virtualKeys |= COREWEBVIEW2_MOUSE_EVENT_VIRTUAL_KEYS_MIDDLE_BUTTON;
    }
    if (event.modifiers & input_flags::kModifierShift)
    {
        virtualKeys |= COREWEBVIEW2_MOUSE_EVENT_VIRTUAL_KEYS_SHIFT;
    }
    if (event.modifiers & input_flags::kModifierCtrl)
    {
        virtualKeys |= COREWEBVIEW2_MOUSE_EVENT_VIRTUAL_KEYS_CONTROL;
    }

    POINT point = {};
    point.x = static_cast<LONG>(std::lround(event.x));
    point.y = static_cast<LONG>(std::lround(event.y));
    const HRESULT hr = entry->compController->SendMouseInput(kind, virtualKeys, mouseData, point);
    // LEAVE 是尽力而为（宿主窗口销毁/控制器重建瞬间可能返回无效状态），失败不告警；
    // 其他事件失败只记一次，避免鼠标移动高频刷屏。
    if (FAILED(hr) && event.type != InputEvent::Type::Leave && !entry->inputFailLogged)
    {
        entry->inputFailLogged = true;
        log::Warn("WebView2 SendMouseInput 失败：display={} type={} hr=0x{:08X}",
                  event.displayIndex, static_cast<int>(event.type), static_cast<unsigned>(hr));
    }
}

// 处理 JS 通过 chrome.webview.postMessage 发来的 JSON 消息（协议 v2，兼容 version 1）：
//   ready → 页面就绪：标记 ready，并同步当前 state / properties / system（之后 App 推送 audio）
//   state → 页面回传执行暂停/恢复后的真实状态（仅日志）
//   error → 页面上报的错误/视频播放错误
//   非法 JSON / 非对象 / 缺 type / 不支持的版本 / 未知类型：写告警并忽略，不影响宿主运行
void WebPlayer::OnWebMessage(std::size_t displayIndex, std::string_view json)
{
    DisplayEntry* entry = FindEntry(displayIndex);
    if (!entry)
    {
        return;  // 显示器已卸载，消息直接忽略
    }

    json::Value doc;
    json::ParseError parseError;
    if (!json::Parse(json, doc, &parseError))
    {
        log::Warn("JS 事件：display={} 非法 JSON（{}；原始内容：{}）", displayIndex,
                  parseError.message, json);
        return;
    }
    if (!doc.IsObject())
    {
        log::Warn("JS 事件：display={} 顶层不是对象（{}）", displayIndex, json);
        return;
    }
    const json::Value* typeValue = doc.Find("type");
    if (!typeValue || !typeValue->IsString() || typeValue->StringValue().empty())
    {
        log::Warn("JS 事件：display={} 缺少字符串字段 type（{}）", displayIndex, json);
        return;
    }
    const json::Value* versionValue = doc.Find("version");
    const std::int64_t version = versionValue ? versionValue->IntValue(-1) : -1;
    if (version != 1 && version != 2)
    {
        log::Warn("JS 事件：display={} 不支持的协议版本（{}）", displayIndex, json);
        return;
    }

    const std::string& type = typeValue->StringValue();
    if (type == "ready")
    {
        entry->ready = true;
        log::Info("JS 事件：display={} ready（v{}：{}）", displayIndex, version, json);
        // 页面就绪后同步当前状态（重挂/Explorer 重启后状态不丢）
        SendStateTo(*entry);
        if (hasProperties_)
        {
            SendPropertiesTo(*entry);
        }
        if (hasSystemState_)
        {
            SendSystemTo(*entry);
        }
        if (hasVolume_)
        {
            SendVolumeTo(*entry);
        }
        if (paused_ && AllowSuspendForPauseReasons(pauseReasons_))
        {
            // 锁屏暂停：页面就绪并同步状态后立即挂起省内存
            SetEntrySuspended(*entry, true);
        }
        else if (paused_)
        {
            SetMemoryTargetLevel(COREWEBVIEW2_MEMORY_USAGE_TARGET_LEVEL_LOW,
                                 entry->webview.Get());
        }
    }
    else if (type == "state")
    {
        log::Info("JS 事件：display={} state（{}）", displayIndex, json);
    }
    else if (type == "error")
    {
        log::Error("JS 事件：display={} error（{}）", displayIndex, json);
    }
    else
    {
        log::Warn("JS 事件：display={} 未知类型 \"{}\"（{}）", displayIndex, type, json);
    }
}

// 协议 v2 state 消息：暂停状态 + 暂停原因数组
std::wstring WebPlayer::BuildStateJson() const
{
    json::Value message = MakeProtocolMessage("state");
    message.Set("paused", json::Value::MakeBool(paused_));
    json::Value reasons = json::Value::MakeArray({});
    if (paused_)
    {
        for (const std::string& reason : SplitCsv(pauseReasons_))
        {
            reasons.Push(json::Value::MakeString(reason));
        }
    }
    message.Set("reasons", reasons);
    // 帧率上限（0=不限）：注入的 rAF 脚本据此调整节流门限
    message.Set("fpsLimit", json::Value::MakeNumber(frameLimitFps_));
    return text::Utf8ToWide(json::Serialize(message));
}

// 协议 v2 properties 消息：当前属性值（完整快照，初始化与每次变更都发送）
std::wstring WebPlayer::BuildPropertiesJson() const
{
    json::Value message = MakeProtocolMessage("properties");
    json::Value values = json::Value::MakeObject({});
    for (const auto& [key, value] : propertyValues_)
    {
        values.Set(key, value);
    }
    message.Set("values", values);
    return text::Utf8ToWide(json::Serialize(message));
}

// 协议 v2 system 消息：时间 / 电源 / 显示 / 会话 / 全屏状态
std::wstring WebPlayer::BuildSystemJson(const core::SystemState& state) const
{
    json::Value message = MakeProtocolMessage("system");

    json::Value time = json::Value::MakeObject({});
    time.Set("unixMs", json::Value::MakeNumber(static_cast<double>(state.unixMs)));
    time.Set("utcOffsetMinutes", json::Value::MakeNumber(state.utcOffsetMinutes));
    time.Set("year", json::Value::MakeNumber(state.year));
    time.Set("month", json::Value::MakeNumber(state.month));
    time.Set("day", json::Value::MakeNumber(state.day));
    time.Set("hour", json::Value::MakeNumber(state.hour));
    time.Set("minute", json::Value::MakeNumber(state.minute));
    time.Set("second", json::Value::MakeNumber(state.second));
    time.Set("weekday", json::Value::MakeNumber(state.weekday));
    message.Set("time", time);

    json::Value power = json::Value::MakeObject({});
    power.Set("onAc", json::Value::MakeBool(state.onAcPower));
    power.Set("hasBattery", json::Value::MakeBool(state.hasBattery));
    power.Set("batteryPercent", json::Value::MakeNumber(state.batteryPercent));
    power.Set("charging", json::Value::MakeBool(state.charging));
    message.Set("power", power);

    json::Value display = json::Value::MakeObject({});
    display.Set("count", json::Value::MakeNumber(state.monitorCount));
    display.Set("width", json::Value::MakeNumber(state.primaryWidth));
    display.Set("height", json::Value::MakeNumber(state.primaryHeight));
    display.Set("dpi", json::Value::MakeNumber(state.dpi));
    display.Set("scale", json::Value::MakeNumber(state.scale));
    message.Set("display", display);

    json::Value session = json::Value::MakeObject({});
    session.Set("locked", json::Value::MakeBool(state.sessionLocked));
    session.Set("remote", json::Value::MakeBool(state.remoteSession));
    message.Set("session", session);

    message.Set("fullscreen", json::Value::MakeBool(state.fullscreenAppActive));
    return text::Utf8ToWide(json::Serialize(message));
}

// 向单个页面发送宿主状态事件（PostWebMessageAsJson：JS 侧 event.data 直接是解析好的对象）
void WebPlayer::SendStateTo(DisplayEntry& entry)
{
    if (!entry.webview)
    {
        return;
    }
    const std::wstring json = BuildStateJson();
    const HRESULT hr = entry.webview->PostWebMessageAsJson(json.c_str());
    if (FAILED(hr))
    {
        log::Error("宿主事件发送失败：display={} state paused={} hr=0x{:08X}", entry.index,
                   paused_, static_cast<unsigned>(hr));
        return;
    }
    log::Info("宿主事件：display={} state paused={} reasons=[{}]", entry.index, paused_,
              paused_ ? pauseReasons_ : std::string());
}

void WebPlayer::SendPropertiesTo(DisplayEntry& entry)
{
    if (!entry.webview)
    {
        return;
    }
    const std::wstring json = BuildPropertiesJson();
    const HRESULT hr = entry.webview->PostWebMessageAsJson(json.c_str());
    if (FAILED(hr))
    {
        log::Error("宿主事件发送失败：display={} properties hr=0x{:08X}", entry.index,
                   static_cast<unsigned>(hr));
        return;
    }
    log::Info("宿主事件：display={} properties（{}）", entry.index, WideToUtf8(json));
}

// 协议 v2 volume 消息：运行时音量 0..100 + 静音
std::wstring WebPlayer::BuildVolumeJson() const
{
    json::Value message = MakeProtocolMessage("volume");
    message.Set("volume", json::Value::MakeNumber(volume_));
    message.Set("muted", json::Value::MakeBool(muted_));
    return text::Utf8ToWide(json::Serialize(message));
}

void WebPlayer::SendVolumeTo(DisplayEntry& entry)
{
    if (!entry.webview)
    {
        return;
    }
    const std::wstring json = BuildVolumeJson();
    const HRESULT hr = entry.webview->PostWebMessageAsJson(json.c_str());
    if (FAILED(hr))
    {
        log::Warn("宿主事件发送失败：display={} volume hr=0x{:08X}", entry.index,
                  static_cast<unsigned>(hr));
    }
}

void WebPlayer::SendSystemTo(DisplayEntry& entry)
{
    if (!entry.webview)
    {
        return;
    }
    const std::wstring json = BuildSystemJson(lastSystemState_);
    const HRESULT hr = entry.webview->PostWebMessageAsJson(json.c_str());
    if (FAILED(hr))
    {
        if (!entry.systemLogged)
        {
            entry.systemLogged = true;
            log::Error("宿主事件发送失败：display={} system hr=0x{:08X}", entry.index,
                       static_cast<unsigned>(hr));
        }
        return;
    }
    if (!entry.systemLogged)
    {
        entry.systemLogged = true;
        log::Info("宿主事件：display={} 开始接收 system 状态（约 1Hz/变化时）", entry.index);
    }
}

// 挂起/恢复单个显示器页面的 WebView2（暂停时降低内存占用）
void WebPlayer::SetEntrySuspended(DisplayEntry& entry, bool suspend)
{
    if (!entry.webview)
    {
        return;
    }
    if (suspend)
    {
        if (entry.suspended || entry.suspendPending || !entry.ready || !entry.active)
        {
            return;
        }
        Microsoft::WRL::ComPtr<ICoreWebView2_19> webview19;
        if (SUCCEEDED(entry.webview.As(&webview19)) && webview19)
        {
            webview19->put_MemoryUsageTargetLevel(COREWEBVIEW2_MEMORY_USAGE_TARGET_LEVEL_LOW);
        }
        Microsoft::WRL::ComPtr<ICoreWebView2_3> webview3;
        if (FAILED(entry.webview.As(&webview3)) || !webview3)
        {
            return;
        }
        // TrySuspend 要求页面不可见：先隐藏控制器（暂停期间壁纸被遮挡，不影响观感）
        if (entry.controller)
        {
            entry.controller->put_IsVisible(FALSE);
        }
        const std::size_t displayIndex = entry.index;
        entry.suspendPending = true;
        const HRESULT hr = webview3->TrySuspend(
            Microsoft::WRL::Callback<ICoreWebView2TrySuspendCompletedHandler>(
                [this, displayIndex](HRESULT result, BOOL succeeded) -> HRESULT {
                    DisplayEntry* target = FindEntry(displayIndex);
                    if (!target || !target->webview)
                    {
                        return S_OK;
                    }
                    target->suspendPending = false;
                    if (FAILED(result) || !succeeded)
                    {
                        log::Warn("WebPlayer：挂起页面失败 display={} hr=0x{:08X} succeeded={}",
                                  displayIndex, static_cast<unsigned>(result),
                                  succeeded ? 1 : 0);
                        if (target->controller)
                        {
                            target->controller->put_IsVisible(TRUE);
                        }
                        return S_OK;
                    }
                    target->suspended = true;
                    log::Info("WebPlayer：display={} 页面已挂起（暂停时降低内存占用）",
                              displayIndex);
                    if (!paused_ || !AllowSuspendForPauseReasons(pauseReasons_))
                    {
                        // 挂起期间暂停已解除：立即恢复并重发状态
                        SetEntrySuspended(*target, false);
                        SendStateTo(*target);
                    }
                    return S_OK;
                })
                .Get());
        if (FAILED(hr))
        {
            entry.suspendPending = false;
            if (entry.controller)
            {
                entry.controller->put_IsVisible(TRUE);
            }
            log::Warn("WebPlayer：发起挂起页面失败 display={} hr=0x{:08X}", displayIndex,
                      static_cast<unsigned>(hr));
        }
        return;
    }

    Microsoft::WRL::ComPtr<ICoreWebView2_19> webview19;
    if (SUCCEEDED(entry.webview.As(&webview19)) && webview19)
    {
        webview19->put_MemoryUsageTargetLevel(COREWEBVIEW2_MEMORY_USAGE_TARGET_LEVEL_NORMAL);
    }
    if (entry.suspended)
    {
        Microsoft::WRL::ComPtr<ICoreWebView2_3> webview3;
        if (SUCCEEDED(entry.webview.As(&webview3)) && webview3)
        {
            const HRESULT hr = webview3->Resume();
            if (FAILED(hr))
            {
                log::Warn("WebPlayer：恢复页面失败 display={} hr=0x{:08X}", entry.index,
                          static_cast<unsigned>(hr));
            }
            else
            {
                log::Info("WebPlayer：display={} 页面已恢复（解除暂停）", entry.index);
            }
        }
        entry.suspended = false;
    }
    if (entry.controller)
    {
        entry.controller->put_IsVisible(TRUE);
    }
}

// 切换暂停状态：保存到 paused_ 与 pauseReasons_，并广播给所有已 ready 的页面。
// 未 ready 的页面在 ready 回调里会自动收到当前状态，不会漏发。
// 暂停时额外挂起 WebView2（TrySuspend + 低内存目标）以释放渲染/脚本内存，恢复时先 Resume 再广播。
void WebPlayer::SetPaused(bool paused, std::string_view reason)
{
    paused_ = paused;
    pauseReasons_ = paused ? std::string(reason) : std::string();
    const bool canSuspend = paused_ && AllowSuspendForPauseReasons(pauseReasons_);
    if (!canSuspend)
    {
        // 解除暂停，或暂停原因变为壁纸可见（如仅用户暂停/电池）：恢复显示并取消挂起
        for (auto& entry : entries_)
        {
            if (entry->webview)
            {
                SetEntrySuspended(*entry, false);
            }
        }
    }
    std::size_t sent = 0;
    for (auto& entry : entries_)
    {
        if (entry->ready)
        {
            SendStateTo(*entry);
            ++sent;
        }
    }
    if (canSuspend)
    {
        for (auto& entry : entries_)
        {
            if (entry->webview && entry->ready)
            {
                SetEntrySuspended(*entry, true);
            }
        }
    }
    else if (paused_)
    {
        // 壁纸仍可能可见（全屏/最大化/用户/电池暂停）：只把内存目标降为 Low，不隐藏内容
        for (auto& entry : entries_)
        {
            if (entry->webview)
            {
                SetMemoryTargetLevel(COREWEBVIEW2_MEMORY_USAGE_TARGET_LEVEL_LOW,
                                     entry->webview.Get());
            }
        }
    }
    log::Info("WebPlayer 暂停状态：paused={}（原因：{}），通知 {} 个就绪页面", paused_,
              reason.empty() ? std::string_view("无") : reason, sent);
}

// 帧率上限：保存后通过 state.fpsLimit 通知已就绪页面（未 ready 页面 ready 时自动同步）
void WebPlayer::SetFrameLimit(int fps)
{
    if (!(fps == 0 || (fps >= 5 && fps <= 240)))
    {
        log::Warn("WebPlayer 忽略非法帧率上限：{}", fps);
        return;
    }
    const bool changed = frameLimitFps_ != fps;
    frameLimitFps_ = fps;
    if (!changed)
    {
        return;
    }
    std::size_t sent = 0;
    for (auto& entry : entries_)
    {
        if (entry->ready)
        {
            SendStateTo(*entry);
            ++sent;
        }
    }
    const std::string desc = fps > 0 ? std::to_string(fps) + " fps" : std::string("不限");
    log::Info("WebPlayer 帧率上限设置：{}，通知 {} 个就绪页面", desc, sent);
}

// Step 3 宿主服务事件：属性值变化（初始化时 App 也会调用一次）
void WebPlayer::OnPropertiesChanged(const core::PropertyValues& values)
{
    hasProperties_ = true;
    propertyValues_ = values;
    std::size_t sent = 0;
    for (auto& entry : entries_)
    {
        if (entry->ready)
        {
            SendPropertiesTo(*entry);
            ++sent;
        }
    }
    log::Info("宿主事件：properties 已更新（{} 项），通知 {} 个就绪页面", values.size(), sent);
}

// 运行时音量/静音：保存后广播给已 ready 页面；未 ready 页面在 ready 时补发。
void WebPlayer::SetVolume(int volume, bool muted)
{
    volume = volume < 0 ? 0 : (volume > 100 ? 100 : volume);
    const bool changed = !hasVolume_ || volume_ != volume || muted_ != muted;
    hasVolume_ = true;
    volume_ = volume;
    muted_ = muted;
    if (!changed)
    {
        return;
    }
    std::size_t sent = 0;
    for (auto& entry : entries_)
    {
        if (entry->ready)
        {
            SendVolumeTo(*entry);
            ++sent;
        }
    }
    log::Info("WebPlayer 音量设置：volume={} muted={}，通知 {} 个就绪页面", volume_, muted_,
              sent);
}

// Step 3 宿主服务事件：音频频谱帧（约 30Hz）。
// 仅当壁纸包声明 system-audio 权限、当前未暂停且页面已 ready 时投递；
// 暂停时直接丢弃（音乐可视化随 PauseState 同步暂停/恢复）。
void WebPlayer::OnAudioFrame(const core::AudioFrame& frame)
{
    if (!systemAudioAllowed_ || paused_)
    {
        return;
    }
    bool anyReady = false;
    for (const auto& entry : entries_)
    {
        if (entry->ready)
        {
            anyReady = true;
            break;
        }
    }
    if (!anyReady)
    {
        return;
    }

    json::Value message = MakeProtocolMessage("audio");
    json::Value bands = json::Value::MakeArray({});
    for (const float value : frame.bands)
    {
        // 保留 3 位小数：减小消息体积；静音时四舍五入为 0
        const double rounded = std::round(static_cast<double>(value) * 1000.0) / 1000.0;
        bands.Push(json::Value::MakeNumber(rounded));
    }
    message.Set("bands", bands);
    const std::wstring json = text::Utf8ToWide(json::Serialize(message));

    for (auto& entry : entries_)
    {
        if (!entry->ready || !entry->webview)
        {
            continue;
        }
        const HRESULT hr = entry->webview->PostWebMessageAsJson(json.c_str());
        if (FAILED(hr))
        {
            if (!entry->audioFailLogged)
            {
                entry->audioFailLogged = true;
                log::Error("宿主事件发送失败：display={} audio hr=0x{:08X}", entry->index,
                           static_cast<unsigned>(hr));
            }
            continue;
        }
        if (!entry->audioLogged)
        {
            entry->audioLogged = true;
            log::Info("宿主事件：display={} 开始推送 audio 频谱（{} 段，约 30Hz）", entry->index,
                      core::kAudioBandCount);
        }
    }
}

// Step 3 宿主服务事件：系统状态快照（约 1Hz 或变化时）
void WebPlayer::OnSystemState(const core::SystemState& state)
{
    hasSystemState_ = true;
    lastSystemState_ = state;
    for (auto& entry : entries_)
    {
        if (entry->ready)
        {
            SendSystemTo(*entry);
        }
    }
}

// App 看门狗巡检（每 500ms）：兜底确保 WebView2 组合托管窗口保持鼠标穿透
void WebPlayer::OnWatchdog()
{
    EnsureBrowserWindowClickThrough();
}

// 给 WebView2 浏览器进程创建的顶层组合托管窗口加 WS_EX_TRANSPARENT（见上方说明）。
// 已处理过的窗口不会再匹配候选，空闲巡检不产生进程快照开销。
void WebPlayer::EnsureBrowserWindowClickThrough()
{
    const int applied = ApplyClickThroughToWebViewWindows();
    if (applied <= 0)
    {
        return;
    }
    const ULONGLONG now = GetTickCount64();
    if (!clickThroughLogged_)
    {
        clickThroughLogged_ = true;
        lastClickThroughLogTick_ = now;
        log::Info("WebView2 组合托管窗口已设置鼠标穿透（WS_EX_TRANSPARENT，{} 个窗口）："
                  "避免全屏窗口盖住桌面导致右键/图标点击失效",
                  applied);
    }
    else if (now - lastClickThroughLogTick_ >= 5000)
    {
        lastClickThroughLogTick_ = now;
        log::Info("已重新为 {} 个 WebView2 组合托管窗口设置鼠标穿透（WS_EX_TRANSPARENT）",
                  applied);
    }
}

void WebPlayer::SetEntryActive(DisplayEntry& entry, bool active)
{
    if (entry.active == active)
    {
        return;
    }
    entry.active = active;
    if (active)
    {
        ++activeCount_;
    }
    else if (activeCount_ > 0)
    {
        --activeCount_;
    }
}

// 关闭一个显示器条目：先摘事件/解绑 visual，再 Close 控制器，最后释放 COM 引用。
// 注意：put_RootVisualTarget(nullptr) 把 WebView2 的 visual 树从我们的 overlay 上断开；
// 之后 RenderHost 再释放 visual 就不会有悬空引用。
void WebPlayer::CloseEntry(DisplayEntry& entry)
{
    SetEntryActive(entry, false);

    if (entry.webview)
    {
        if (entry.navToken.value != 0)
        {
            entry.webview->remove_NavigationCompleted(entry.navToken);
        }
        if (entry.processFailedToken.value != 0)
        {
            entry.webview->remove_ProcessFailed(entry.processFailedToken);
        }
        if (entry.webMessageToken.value != 0)
        {
            entry.webview->remove_WebMessageReceived(entry.webMessageToken);
        }
    }
    if (entry.compController)
    {
        if (entry.cursorToken.value != 0)
        {
            entry.compController->remove_CursorChanged(entry.cursorToken);
            entry.cursorToken = {};
        }
        entry.compController->put_RootVisualTarget(nullptr);  // 断开 visual
    }
    if (entry.controller)
    {
        entry.controller->Close();  // 销毁 WebView2 控制器/网页；后续回调不会再进来
    }

    entry.webview.Reset();
    entry.controller.Reset();
    entry.compController.Reset();
    entry.rootVisual.Reset();
    entry.dcomp.Reset();
    entry.controllerRequested = false;
    entry.active = false;
    entry.ready = false;
    entry.suspended = false;
    entry.suspendPending = false;
    entry.webMessageToken = {};
    entry.cursorToken = {};
    entry.inputFailLogged = false;
    entry.cursorLogged = false;
    entry.audioLogged = false;
    entry.audioFailLogged = false;
    entry.systemLogged = false;
    entry.keyboardFailLogged = false;
    entry.blockedNavLogged = false;
    entry.blockedWindowLogged = false;
    entry.blockedDownloadLogged = false;
    entry.blockedNetworkLogged = false;
}

}  // namespace lwp::players
