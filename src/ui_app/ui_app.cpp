// ============================================================================
//  ui_app/ui_app 实现
// ============================================================================

#include "ui_app/ui_app.h"

#include "common/json.h"
#include "common/log.h"
#include "common/text.h"
#include "ui_app/autostart.h"
#include "WebView2EnvironmentOptions.h"

#include <dwmapi.h>
#include <objbase.h>
#include <shellapi.h>
#include <shlwapi.h>
#include <shobjidl.h>

#include <algorithm>
#include <cmath>
#include <cwctype>
#include <format>
#include <system_error>
#include <utility>

namespace mslwp::ui {

namespace log = lwp::log;

namespace {

constexpr wchar_t kWindowTitle[] = L"LivaPaper";
constexpr UINT kMsgTrayIcon = WM_APP + 1;
constexpr UINT kMsgOpenSettings = WM_APP + 3;
constexpr UINT kMsgCoreEvent = WM_APP + 4;   // lParam = new std::string(核心一行 JSON)
constexpr UINT kMsgCoreExited = WM_APP + 5;  // 核心退出

constexpr UINT_PTR kTimerThumb = 1;
constexpr UINT_PTR kTimerSave = 2;
constexpr UINT_PTR kTimerCoreRetry = 3;
constexpr UINT_PTR kTimerUiRelease = 4;
constexpr UINT_PTR kTimerDelete = 5;
constexpr UINT kUiReleaseDelayMs = 10000;  // 隐藏超过 10 秒后释放整套 UI WebView2
constexpr UINT kUiReleaseRetryMs = 2000;   // 缩略图任务占用时稍后重试释放

// 托盘菜单命令 ID（必须避开 0 与低 16 位系统保留区）
constexpr UINT kCmdShowToggle = 1001;
constexpr UINT kCmdTogglePause = 1002;
constexpr UINT kCmdToggleMute = 1003;
constexpr UINT kCmdVolumeBase = 1100;      // +0..5 → 0/20/40/60/80/100%
constexpr UINT kCmdWallpaperBase = 1200;   // +库下标（上限 40 项）
constexpr UINT kCmdSettings = 1300;
constexpr UINT kCmdExit = 1301;
constexpr int kVolumeSteps[] = {0, 20, 40, 60, 80, 100};

// 96 DPI 下的逻辑尺寸（创建时按系统 DPI 缩放）
constexpr int kInitialClientW = 900;
constexpr int kInitialClientH = 640;
constexpr int kMinClientW = 760;
constexpr int kMinClientH = 520;

std::wstring Utf8ToWide(std::string_view s)
{
    return lwp::text::Utf8ToWide(s);
}

std::string WideToUtf8(std::wstring_view s)
{
    return lwp::text::WideToUtf8(s);
}

int ScaleForDpi(int value, UINT dpi)
{
    return MulDiv(value, static_cast<int>(dpi), 96);
}

std::uint64_t Fnv1a64(std::string_view data)
{
    std::uint64_t hash = 1469598103934665603ULL;
    for (const unsigned char c : data)
    {
        hash ^= c;
        hash *= 1099511628211ULL;
    }
    return hash;
}

std::wstring LowerExt(const std::filesystem::path& path)
{
    std::wstring ext = path.extension().wstring();
    for (wchar_t& c : ext)
    {
        c = static_cast<wchar_t>(std::towlower(c));
    }
    return ext;
}

bool IsVideoExtension(const std::wstring& ext)
{
    return ext == L".mp4" || ext == L".webm" || ext == L".mkv" || ext == L".mov" ||
           ext == L".m4v" || ext == L".avi";
}

bool IsImageExtension(const std::wstring& ext)
{
    return ext == L".png" || ext == L".jpg" || ext == L".jpeg" || ext == L".bmp" ||
           ext == L".gif" || ext == L".webp" || ext == L".svg";
}

std::wstring LowerWide(std::wstring s)
{
    for (wchar_t& c : s)
    {
        c = static_cast<wchar_t>(std::towlower(c));
    }
    return s;
}

struct ImportFolderStats
{
    std::uint64_t files = 0;
    std::uint64_t bytes = 0;
};

ImportFolderStats AnalyzeImportFolder(const std::filesystem::path& dir)
{
    ImportFolderStats stats;
    std::error_code ec;
    for (std::filesystem::recursive_directory_iterator it(
             dir, std::filesystem::directory_options::skip_permission_denied, ec),
         end;
         !ec && it != end; it.increment(ec))
    {
        std::error_code typeEc;
        if (it->is_symlink(typeEc))
        {
            continue;
        }
        if (it->is_regular_file(typeEc) && !typeEc)
        {
            ++stats.files;
            std::error_code sizeEc;
            const auto size = it->file_size(sizeEc);
            if (!sizeEc)
            {
                stats.bytes += size;
            }
        }
    }
    return stats;
}

std::wstring CanonicalLowerPath(const std::filesystem::path& p)
{
    std::error_code ec;
    std::filesystem::path canonical = std::filesystem::weakly_canonical(p, ec);
    std::wstring s = (ec ? p : canonical).wstring();
    for (wchar_t& c : s)
    {
        if (c == L'/')
        {
            c = L'\\';
        }
        else
        {
            c = static_cast<wchar_t>(std::towlower(c));
        }
    }
    return s;
}

bool IsSameOrInsidePath(const std::filesystem::path& child, const std::filesystem::path& parent)
{
    std::wstring c = CanonicalLowerPath(child);
    std::wstring p = CanonicalLowerPath(parent);
    if (c.empty() || p.empty())
    {
        return false;
    }
    if (!p.empty() && p.back() != L'\\')
    {
        p.push_back(L'\\');
    }
    return c == p || (c.size() > p.size() && c.compare(0, p.size(), p) == 0);
}

bool ConfirmHtmlFolderImport(HWND hwnd, const std::filesystem::path& parentDir,
                             const ImportFolderStats& stats)
{
    const double mb = static_cast<double>(stats.bytes) / (1024.0 * 1024.0);
    const std::string sizeText = std::format("{:.1f}", mb);
    std::wstring text =
        L"导入 HTML 壁纸时，会把该文件所在的整个文件夹复制到壁纸库，"
        L"以保留相对路径的 CSS/JS/图片等资源：\n\n";
    text += parentDir.wstring();
    text += L"\n\n共 " + std::to_wstring(stats.files) + L" 个文件，约 " +
            Utf8ToWide(sizeText) + L" MB\n\n确定继续导入吗？";
    return MessageBoxW(hwnd, text.c_str(), L"导入 HTML 壁纸",
                       MB_YESNO | MB_ICONQUESTION | MB_DEFBUTTON1) == IDYES;
}

std::string ContentTypeForPath(const std::filesystem::path& path)
{
    const std::wstring ext = LowerExt(path);
    if (ext == L".svg")
    {
        return "image/svg+xml";
    }
    if (ext == L".png")
    {
        return "image/png";
    }
    if (ext == L".jpg" || ext == L".jpeg")
    {
        return "image/jpeg";
    }
    if (ext == L".webp")
    {
        return "image/webp";
    }
    if (ext == L".gif")
    {
        return "image/gif";
    }
    if (ext == L".bmp")
    {
        return "image/bmp";
    }
    return "application/octet-stream";
}

std::string ThumbTokenFor(const std::wstring& id)
{
    return "t" + std::format("{:016x}", Fnv1a64(WideToUtf8(id)));
}

std::string SanitizeFileStem(const std::wstring& id)
{
    std::string out;
    for (const wchar_t c : id)
    {
        if ((c >= L'a' && c <= L'z') || (c >= L'A' && c <= L'Z') || (c >= L'0' && c <= L'9') ||
            c == L'-' || c == L'_')
        {
            out.push_back(static_cast<char>(c));
        }
        else
        {
            out.push_back('_');
        }
    }
    if (out.empty())
    {
        out = "wallpaper";
    }
    if (out.size() > 24)
    {
        out.resize(24);
    }
    return out;
}

const std::string* StringField(const lwp::json::Value& obj, const char* key)
{
    const lwp::json::Value* v = obj.Find(key);
    return (v && v->IsString()) ? &v->StringValue() : nullptr;
}

const lwp::json::Value* Field(const lwp::json::Value& obj, const char* key)
{
    return obj.Find(key);
}

std::wstring TooltipText(const Store& store)
{
    const LibraryItem* cur = store.Current();
    const std::wstring title = cur ? cur->pkg.title : L"（无）";
    std::wstring state;
    if (store.paused())
    {
        state = L"已暂停";
    }
    else if (store.muted())
    {
        state = L"已静音";
    }
    else
    {
        state = L"播放中";
    }
    std::wstring text = L"LivaPaper · " + title + L" · " + state + L" · 音量 " +
                        std::to_wstring(store.volume()) + L"%";
    if (text.size() > 120)
    {
        text.resize(120);
    }
    return text;
}

// 菜单文本里 & 是助记符前缀，转义成 && 才能原样显示
std::wstring EscapeMenuLabel(const std::wstring& text)
{
    std::wstring out;
    out.reserve(text.size() + 4);
    for (const wchar_t c : text)
    {
        if (c == L'&')
        {
            out += L"&&";
        }
        else
        {
            out.push_back(c);
        }
    }
    return out;
}

std::wstring EncodeUrlPath(std::wstring_view text)
{
    const std::string utf8 = WideToUtf8(text);
    static constexpr wchar_t kHex[] = L"0123456789ABCDEF";
    std::wstring out;
    out.reserve(utf8.size() * 3);
    for (const unsigned char c : utf8)
    {
        const bool unreserved = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                                (c >= '0' && c <= '9') || c == '-' || c == '_' || c == '.' ||
                                c == '~' || c == '/';
        if (unreserved)
        {
            out.push_back(static_cast<wchar_t>(c));
        }
        else
        {
            out.push_back(L'%');
            out.push_back(kHex[c >> 4]);
            out.push_back(kHex[c & 0x0F]);
        }
    }
    return out;
}

std::wstring EncodeUrlComponent(std::wstring_view text)
{
    const std::string utf8 = WideToUtf8(text);
    static constexpr wchar_t kHex[] = L"0123456789ABCDEF";
    std::wstring out;
    out.reserve(utf8.size() * 3);
    for (const unsigned char c : utf8)
    {
        const bool unreserved = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                                (c >= '0' && c <= '9') || c == '-' || c == '_' || c == '.' ||
                                c == '~';
        if (unreserved)
        {
            out.push_back(static_cast<wchar_t>(c));
        }
        else
        {
            out.push_back(L'%');
            out.push_back(kHex[c >> 4]);
            out.push_back(kHex[c & 0x0F]);
        }
    }
    return out;
}

// 预览 iframe 桥接脚本（在所有文档创建时注入；只对子帧生效）：
//   1) 为子帧提供 chrome.webview 协议桥（postMessage / addEventListener 与父页面互转），
//      让壁纸页面在实时预览里也能像在核心引擎里一样收发协议 v2 消息（ready/properties 等）；
//   2) 提供通用“预览暂停/恢复”控制：暂停时冻结 requestAnimationFrame 队列、媒体播放、
//      CSS 动画并跳过 setInterval 回调；恢复时续播（真实壁纸的暂停完全独立，不经此路径）。
//   3) 预览动画帧率上限（默认 30fps，可由父页面下发 fpsLimit 动态调整；0=不限），
//      与核心壁纸使用同一套 rAF 节流逻辑，避免 165Hz 屏幕上两个预览空耗数个核心。
constexpr wchar_t kPreviewBridgeScript[] = LR"JS(
(() => {
  if (window === window.top) return;
  if (window.__lwpPreviewBridgeInstalled) return;
  window.__lwpPreviewBridgeInstalled = true;

  const listeners = [];
  const bridge = {
    postMessage(data) {
      try { window.parent.postMessage({ __lwpPreview: 'up', data: data }, '*'); } catch (e) {}
    },
    addEventListener(type, fn) {
      if (type === 'message' && typeof fn === 'function' && listeners.indexOf(fn) < 0) {
        listeners.push(fn);
      }
    },
    removeEventListener(type, fn) {
      const i = listeners.indexOf(fn);
      if (i >= 0) listeners.splice(i, 1);
    },
    dispatch(data) {
      const copy = listeners.slice();
      for (let i = 0; i < copy.length; i++) {
        try { copy[i]({ data: data }); } catch (e) {}
      }
    }
  };
  let installed = false;
  try {
    const chromeObj = window.chrome = window.chrome || {};
    try {
      Object.defineProperty(chromeObj, 'webview', { value: bridge, configurable: true, writable: true });
      installed = chromeObj.webview === bridge;
    } catch (e) {}
    if (!installed) {
      try { chromeObj.webview = bridge; installed = chromeObj.webview === bridge; } catch (e) {}
    }
    if (!installed && chromeObj.webview) {
      try {
        chromeObj.webview.postMessage = bridge.postMessage;
        chromeObj.webview.addEventListener = bridge.addEventListener;
        chromeObj.webview.removeEventListener = bridge.removeEventListener;
      } catch (e) {}
    }
  } catch (e) {}

  let paused = false;
  const rafPending = new Map();
  let rafSeq = 1;
  let rafHandle = 0;
  let rafTimer = 0;
  let lastRafDispatch = -1e9;
  const DEFAULT_RAF_LIMIT_FPS = 30;  // 预览动画默认上限约 30fps（父页面可下发 fpsLimit 调整）
  let rafLimitFps = DEFAULT_RAF_LIMIT_FPS;
  let rafGateMs = 1000 / DEFAULT_RAF_LIMIT_FPS - 1;
  const rafOrig = window.requestAnimationFrame ? window.requestAnimationFrame.bind(window) : null;
  const cafOrig = window.cancelAnimationFrame ? window.cancelAnimationFrame.bind(window) : null;
  function rafClearTimer() { if (rafTimer) { clearTimeout(rafTimer); rafTimer = 0; } }
  function rafClearHandle() { if (rafHandle) { if (cafOrig) cafOrig(rafHandle); rafHandle = 0; } }
  function setRafLimit(fps) {
    if (typeof fps !== 'number' || !isFinite(fps) || fps < 0) return;
    rafLimitFps = fps;
    rafGateMs = fps > 0 ? Math.max(0, 1000 / fps - 1) : 0;
    if (rafTimer) rafClearTimer();
    if (!paused && rafPending.size > 0) rafScheduleWake();
  }
  function rafScheduleWake() {
    if (paused || rafPending.size === 0 || rafHandle || rafTimer) return;
    if (rafLimitFps <= 0) {
      rafHandle = rafOrig(rafPump);
      return;
    }
    const remaining = rafGateMs - (performance.now() - lastRafDispatch);
    if (remaining <= 0) {
      rafHandle = rafOrig(rafPump);
      return;
    }
    rafTimer = setTimeout(() => {
      rafTimer = 0;
      if (!paused && rafPending.size > 0 && !rafHandle) rafHandle = rafOrig(rafPump);
    }, Math.max(0, remaining - 1));
  }
  function rafPump(ts) {
    rafHandle = 0;
    if (paused || rafPending.size === 0) return;
    if (rafLimitFps > 0 && ts - lastRafDispatch < rafGateMs) {
      rafHandle = rafOrig(rafPump);
      return;
    }
    lastRafDispatch = ts;
    const ids = Array.from(rafPending.keys());
    for (let i = 0; i < ids.length; i++) {
      const id = ids[i];
      if (!rafPending.has(id)) continue;
      const cb = rafPending.get(id);
      rafPending.delete(id);
      try { cb(ts); } catch (e) { setTimeout(() => { throw e; }, 0); }
    }
    if (!paused && rafPending.size > 0) rafScheduleWake();
  }
  if (rafOrig) {
    window.requestAnimationFrame = function(cb) {
      const id = rafSeq++;
      rafPending.set(id, cb);
      rafScheduleWake();
      return id;
    };
    window.cancelAnimationFrame = function(id) {
      if (rafPending.has(id)) { rafPending.delete(id); return; }
      if (cafOrig) cafOrig(id);
    };
  }
  if (window.setInterval) {
    const intervalOrig = window.setInterval.bind(window);
    window.setInterval = function(fn, delay) {
      if (typeof fn !== 'function') return intervalOrig(fn, delay);
      return intervalOrig(function() { if (!paused) fn(); }, delay);
    };
  }
  let pauseStyle = null;
  function ensurePauseStyle() {
    if (pauseStyle) return pauseStyle;
    try {
      pauseStyle = document.createElement('style');
      pauseStyle.textContent =
        '*, *::before, *::after { animation-play-state: paused !important; transition: none !important; }';
      pauseStyle.disabled = true;
      (document.head || document.documentElement || document).appendChild(pauseStyle);
    } catch (e) { pauseStyle = null; }
    return pauseStyle;
  }
  function pauseMedia() {
    const media = document.querySelectorAll('video, audio');
    for (let i = 0; i < media.length; i++) {
      try {
        if (!media[i].paused) { media[i].__lwpWasPlaying = true; media[i].pause(); }
      } catch (e) {}
    }
  }
  function resumeMedia() {
    const media = document.querySelectorAll('video, audio');
    for (let i = 0; i < media.length; i++) {
      try {
        const m = media[i];
        if (m.__lwpWasPlaying || m.autoplay || m.loop) {
          m.__lwpWasPlaying = false;
          const p = m.play();
          if (p && p.catch) p.catch(() => {});
        }
      } catch (e) {}
    }
  }
  function setPaused(next) {
    if (next === paused) return;
    paused = next;
    if (paused) {
      const st = ensurePauseStyle();
      if (st) st.disabled = false;
      pauseMedia();
      rafClearTimer();
      rafClearHandle();
    } else {
      if (pauseStyle) pauseStyle.disabled = true;
      resumeMedia();
      rafScheduleWake();
    }
  }
  window.addEventListener('message', (event) => {
    const d = event.data;
    if (!d || typeof d !== 'object' || d.__lwpPreview !== 'down') return;
    if (typeof d.fpsLimit === 'number') setRafLimit(d.fpsLimit);
    if (d.control === 'pause') setPaused(true);
    else if (d.control === 'resume') setPaused(false);
    else if (d.control === 'toggle') setPaused(!paused);
    if (d.message !== undefined) bridge.dispatch(d.message);
  });
})();
)JS";

}  // namespace

// ============================================================================
//  启动与消息循环
// ============================================================================

int UiApp::Run(HINSTANCE instance, int showCmd, std::vector<std::filesystem::path> extraLibraries,
               bool startHidden)
{
    instance_ = instance;
    extraLibraries_ = std::move(extraLibraries);
    startHidden_ = startHidden;
    paths_ = AppPaths::Resolve();
    store_ = Store(paths_);

    // 旧版本注册表启动项（MSLiveWallpaper）迁移到 LivaPaper 并清理旧值
    MigrateLegacyAutoStart(paths_.exeDir / L"LivaPaper.exe");
    autostartEnabled_ = IsAutoStartEnabled();
    if (autostartEnabled_)
    {
        std::string autoErr;
        if (!SetAutoStartEnabled(true, paths_.exeDir / L"LivaPaper.exe", autoErr))
        {
            log::Warn("刷新开机自启动项路径失败：{}", autoErr);
        }
        log::Info("开机自启动：已开启（HKCU Run 启动项存在）");
    }

    wchar_t devBuf[8];
    devToolsEnabled_ = GetEnvironmentVariableW(L"LIVAPAPER_UI_DEVTOOLS", devBuf, 8) > 0 ||
                       GetEnvironmentVariableW(L"MSLWP_UI_DEVTOOLS", devBuf, 8) > 0;

    store_.LoadSettings();
    paths_ = store_.Paths();  // settings.json 可能指定了自定义壁纸库位置

    log::Info("LivaPaper UI 启动（UI 原型 0.1.0）");
    log::Info("路径：exe={}，ui={}，内置壁纸库={}，用户壁纸库={}，缩略图缓存={}",
              WideToUtf8(paths_.exeDir.wstring()), WideToUtf8(paths_.uiDir.wstring()),
              WideToUtf8(paths_.builtinWallpapers.wstring()),
              WideToUtf8(paths_.userWallpapers.wstring()),
              WideToUtf8(paths_.thumbCacheDir.wstring()));

    store_.ScanLibraries(extraLibraries_);
    RebuildThumbnailPlan();
    uiHidden_ = startHidden_;
    if (!CreateMainWindow(instance_, showCmd))
    {
        log::Error("主窗口创建失败，程序退出");
        return 1;
    }
    if (store_.dirty())
    {
        store_.SaveSettings();
    }

    // 启动核心壁纸服务（LivaPaperCore.exe --managed），把 UI 与真实桌面壁纸合并为一个入口
    coreClient_.SetEventSink([this](CoreClient::EventKind kind, const std::string& line) {
        auto* payload = new std::string(line);
        const UINT msg = kind == CoreClient::EventKind::Line ? kMsgCoreEvent : kMsgCoreExited;
        if (!PostMessageW(hwnd_, msg, 0, reinterpret_cast<LPARAM>(payload)))
        {
            delete payload;
        }
    });
    coreShutdown_ = false;
    StartCore();

    if (!startHidden_)
    {
        InitWebView();
        EnsureThumbTimer();
    }
    else
    {
        log::Info("开机自启动隐藏启动：延迟创建 UI WebView2（首次打开主界面时创建）");
    }

    MSG msg;
    while (GetMessageW(&msg, nullptr, 0, 0) > 0)
    {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
    SaveNow();
    log::Info("LivaPaper UI 退出（退出码 {}）", msg.wParam);
    return static_cast<int>(msg.wParam);
}

// ============================================================================
//  窗口
// ============================================================================

LRESULT CALLBACK UiApp::StaticWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam)
{
    UiApp* self = reinterpret_cast<UiApp*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    if (msg == WM_NCCREATE)
    {
        auto* cs = reinterpret_cast<CREATESTRUCTW*>(lParam);
        self = static_cast<UiApp*>(cs->lpCreateParams);
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
        if (self)
        {
            self->hwnd_ = hwnd;
        }
    }
    if (self)
    {
        return self->WndProc(hwnd, msg, wParam, lParam);
    }
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

LRESULT UiApp::WndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam)
{
    switch (msg)
    {
    case WM_GETMINMAXINFO:
    {
        auto* mmi = reinterpret_cast<MINMAXINFO*>(lParam);
        const UINT dpi = GetDpiForWindow(hwnd);
        RECT rc{0, 0, ScaleForDpi(kMinClientW, dpi), ScaleForDpi(kMinClientH, dpi)};
        AdjustWindowRectExForDpi(&rc, WS_OVERLAPPEDWINDOW | WS_CLIPCHILDREN, FALSE, 0, dpi);
        mmi->ptMinTrackSize.x = rc.right - rc.left;
        mmi->ptMinTrackSize.y = rc.bottom - rc.top;
        return 0;
    }
    case WM_SIZE:
        ResizeWebViewToClient();
        if (wParam == SIZE_MINIMIZED)
        {
            if (!uiHidden_)
            {
                OnUiHidden();
            }
        }
        else if (wParam == SIZE_RESTORED || wParam == SIZE_MAXIMIZED)
        {
            if (uiHidden_)
            {
                OnUiShown();
            }
        }
        return 0;
    case WM_DPICHANGED:
    {
        const auto* suggested = reinterpret_cast<const RECT*>(lParam);
        SetWindowPos(hwnd, nullptr, suggested->left, suggested->top,
                     suggested->right - suggested->left, suggested->bottom - suggested->top,
                     SWP_NOZORDER | SWP_NOACTIVATE);
        ResizeWebViewToClient();
        return 0;
    }
    case WM_ERASEBKGND:
        return 1;
    case WM_TIMER:
        if (wParam == kTimerThumb)
        {
            ProcessThumbQueue();
        }
        else if (wParam == kTimerSave)
        {
            if (saveTimer_)
            {
                KillTimer(hwnd, kTimerSave);
                saveTimer_ = 0;
            }
            if (store_.dirty())
            {
                store_.SaveSettings();
            }
        }
        else if (wParam == kTimerCoreRetry)
        {
            if (coreRetryTimer_)
            {
                KillTimer(hwnd, kTimerCoreRetry);
                coreRetryTimer_ = 0;
            }
            if (!exiting_ && !coreShutdown_)
            {
                StartCore();
            }
        }
        else if (wParam == kTimerUiRelease)
        {
            if (!uiHidden_ || IsUiEffectivelyVisible())
            {
                CancelUiReleaseTimer();
                return 0;
            }
            if (thumbsBusy_)
            {
                // 缩略图同步任务还在嵌套消息泵里使用 WebView2，稍后重试释放
                KillTimer(hwnd, kTimerUiRelease);
                uiReleaseTimer_ = SetTimer(hwnd, kTimerUiRelease, kUiReleaseRetryMs, nullptr);
                return 0;
            }
            CancelUiReleaseTimer();
            ReleaseUiWebView();
        }
        else if (wParam == kTimerDelete)
        {
            ProcessPendingDeletes();
        }
        return 0;
    case WM_HOTKEY:
        if (wParam == 1)
        {
            log::Info("收到全局热键 Ctrl+Alt+P");
            TogglePause();
        }
        else if (wParam == 2)
        {
            log::Info("收到全局热键 Ctrl+Alt+M");
            ToggleMute();
        }
        return 0;
    case WM_CLOSE:
        if (exiting_)
        {
            DestroyWindow(hwnd);
        }
        else
        {
            HideToTray();
        }
        return 0;
    case WM_QUERYENDSESSION:
        SaveNow();
        return TRUE;
    case WM_ENDSESSION:
        if (wParam)
        {
            exiting_ = true;
            DestroyWindow(hwnd);
        }
        return 0;
    case WM_DESTROY:
        closing_ = true;
        exiting_ = true;
        coreShutdown_ = true;
        ++webViewGeneration_;
        CancelUiReleaseTimer();
        if (thumbTimer_)
        {
            KillTimer(hwnd, kTimerThumb);
            thumbTimer_ = 0;
        }
        if (saveTimer_)
        {
            KillTimer(hwnd, kTimerSave);
            saveTimer_ = 0;
        }
        if (coreRetryTimer_)
        {
            KillTimer(hwnd, kTimerCoreRetry);
            coreRetryTimer_ = 0;
        }
        if (deleteTimer_)
        {
            KillTimer(hwnd, kTimerDelete);
            deleteTimer_ = 0;
        }
        pendingDeletes_.clear();
        coreClient_.Shutdown();
        RemoveTrayIcon();
        UnregisterHotKey(hwnd, 1);
        UnregisterHotKey(hwnd, 2);
        thumbs_.Shutdown();
        if (webview_ && webMessageToken_.value != 0)
        {
            webview_->remove_WebMessageReceived(webMessageToken_);
            webMessageToken_ = {};
        }
        if (webview_ && webResourceToken_.value != 0)
        {
            webview_->remove_WebResourceRequested(webResourceToken_);
            webResourceToken_ = {};
        }
        if (webview_ && navCompletedToken_.value != 0)
        {
            webview_->remove_NavigationCompleted(navCompletedToken_);
            navCompletedToken_ = {};
        }
        if (webview_ && permissionToken_.value != 0)
        {
            webview_->remove_PermissionRequested(permissionToken_);
            permissionToken_ = {};
        }
        if (webview_ && newWindowToken_.value != 0)
        {
            webview_->remove_NewWindowRequested(newWindowToken_);
            newWindowToken_ = {};
        }
        if (controller_)
        {
            controller_->Close();
        }
        webview_.Reset();
        controller_.Reset();
        env_.Reset();
        hwnd_ = nullptr;
        PostQuitMessage(0);
        return 0;
    case kMsgTrayIcon:
    {
        // NOTIFYICON_VERSION_4：LOWORD(lParam) 为事件（WM_CONTEXTMENU / NIN_SELECT 等）
        const UINT event = LOWORD(lParam);
        if (event == WM_CONTEXTMENU)
        {
            ShowTrayMenu();
        }
        else if (event == NIN_SELECT || event == NIN_KEYSELECT || event == WM_LBUTTONUP ||
                 event == WM_LBUTTONDBLCLK)
        {
            ShowMainWindow();
        }
        return 0;
    }
    case kUiMsgShowWindow:
        ShowMainWindow();
        return 0;
    case kMsgOpenSettings:
        ShowMainWindow();
        SendToUiRaw("{\"type\":\"openSettings\"}");
        return 0;
    case kMsgCoreEvent:
    {
        auto* line = reinterpret_cast<std::string*>(lParam);
        if (line)
        {
            OnCoreEvent(*line);
            delete line;
        }
        return 0;
    }
    case kMsgCoreExited:
    {
        auto* line = reinterpret_cast<std::string*>(lParam);
        delete line;
        OnCoreExited();
        return 0;
    }
    default:
        break;
    }

    if (taskbarCreatedMsg_ != 0 && msg == taskbarCreatedMsg_)
    {
        // Explorer 重启后托盘图标会丢失，需要重新添加
        trayAdded_ = false;
        AddTrayIcon();
        UpdateTrayTooltip();
        log::Info("收到 TaskbarCreated，已重新添加托盘图标");
        return 0;
    }
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

bool UiApp::CreateMainWindow(HINSTANCE instance, int showCmd)
{
    // 窗口/托盘图标：assets/ui/app.ico（缺失时退回系统默认图标）
    const std::wstring iconPath = (paths_.uiDir / L"app.ico").wstring();
    icon_ = static_cast<HICON>(LoadImageW(instance, iconPath.c_str(), IMAGE_ICON,
                                          GetSystemMetrics(SM_CXICON),
                                          GetSystemMetrics(SM_CYICON), LR_LOADFROMFILE));
    iconSmall_ = static_cast<HICON>(LoadImageW(instance, iconPath.c_str(), IMAGE_ICON,
                                               GetSystemMetrics(SM_CXSMICON),
                                               GetSystemMetrics(SM_CYSMICON), LR_LOADFROMFILE));
    if (!icon_)
    {
        icon_ = LoadIconW(nullptr, IDI_APPLICATION);
    }
    if (!iconSmall_)
    {
        iconSmall_ = icon_;
    }

    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.style = CS_HREDRAW | CS_VREDRAW;
    wc.lpfnWndProc = StaticWndProc;
    wc.hInstance = instance;
    wc.hIcon = icon_;
    wc.hIconSm = iconSmall_;
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.lpszClassName = kUiWindowClass;
    if (!RegisterClassExW(&wc) && GetLastError() != ERROR_CLASS_ALREADY_EXISTS)
    {
        log::Error("注册主窗口类失败：GetLastError={}", GetLastError());
        return false;
    }

    const UINT dpi = GetDpiForSystem();
    RECT rc{0, 0, ScaleForDpi(kInitialClientW, dpi), ScaleForDpi(kInitialClientH, dpi)};
    const DWORD style = WS_OVERLAPPEDWINDOW | WS_CLIPCHILDREN;
    AdjustWindowRectExForDpi(&rc, style, FALSE, 0, dpi);
    const int width = rc.right - rc.left;
    const int height = rc.bottom - rc.top;

    MONITORINFO mi{};
    mi.cbSize = sizeof(mi);
    GetMonitorInfoW(MonitorFromPoint(POINT{0, 0}, MONITOR_DEFAULTTOPRIMARY), &mi);
    const int x = mi.rcWork.left + ((mi.rcWork.right - mi.rcWork.left) - width) / 2;
    const int y = mi.rcWork.top + ((mi.rcWork.bottom - mi.rcWork.top) - height) / 2;

    hwnd_ = CreateWindowExW(0, kUiWindowClass, kWindowTitle, style, x, y, width, height, nullptr,
                            nullptr, instance, this);
    if (!hwnd_)
    {
        log::Error("创建主窗口失败：GetLastError={}", GetLastError());
        return false;
    }
    taskbarCreatedMsg_ = RegisterWindowMessageW(L"TaskbarCreated");
    AddTrayIcon();
    RegisterGlobalHotkeys();
    ApplyWindowTheme();
    if (startHidden_)
    {
        ShowWindow(hwnd_, SW_HIDE);
        log::Info("主窗口已创建（开机自启动模式：隐藏到托盘；逻辑客户区 {}×{}，DPI {}）",
                  kInitialClientW, kInitialClientH, dpi);
        return true;
    }
    const int cmd = (showCmd == SW_HIDE || showCmd == 0) ? SW_SHOWNORMAL : showCmd;
    ShowWindow(hwnd_, cmd);
    UpdateWindow(hwnd_);
    log::Info("主窗口已创建（逻辑客户区 {}×{}，DPI {}）", kInitialClientW, kInitialClientH, dpi);
    return true;
}

void UiApp::ResizeWebViewToClient()
{
    if (!controller_ || !hwnd_)
    {
        return;
    }
    RECT rc{};
    GetClientRect(hwnd_, &rc);
    controller_->put_Bounds(rc);
}

void UiApp::ApplyWindowTheme()
{
    if (!hwnd_)
    {
        return;
    }
    const bool dark = store_.theme() == "dark";
    const BOOL darkMode = dark ? TRUE : FALSE;
    // Win11 DWM 属性编号（部分旧系统会忽略，返回失败不影响功能）
    constexpr DWORD kDwmwaUseImmersiveDarkMode = 20;
    constexpr DWORD kDwmwaBorderColor = 34;
    constexpr DWORD kDwmwaCaptionColor = 35;
    constexpr DWORD kDwmwaTextColor = 36;
    DwmSetWindowAttribute(hwnd_, kDwmwaUseImmersiveDarkMode, &darkMode, sizeof(darkMode));
    const COLORREF caption = dark ? RGB(12, 14, 17) : RGB(233, 231, 224);
    const COLORREF text = dark ? RGB(232, 237, 242) : RGB(27, 26, 23);
    const COLORREF border = dark ? RGB(44, 51, 61) : RGB(35, 33, 28);
    DwmSetWindowAttribute(hwnd_, kDwmwaCaptionColor, &caption, sizeof(caption));
    DwmSetWindowAttribute(hwnd_, kDwmwaTextColor, &text, sizeof(text));
    DwmSetWindowAttribute(hwnd_, kDwmwaBorderColor, &border, sizeof(border));
}

void UiApp::ShowMainWindow()
{
    if (!hwnd_)
    {
        return;
    }
    if (IsIconic(hwnd_))
    {
        ShowWindow(hwnd_, SW_RESTORE);
    }
    ShowWindow(hwnd_, SW_SHOW);
    SetForegroundWindow(hwnd_);
    ResizeWebViewToClient();
    OnUiShown();
}

void UiApp::ToggleWindowVisibility()
{
    if (hwnd_ && IsWindowVisible(hwnd_) && !IsIconic(hwnd_))
    {
        ShowWindow(hwnd_, SW_HIDE);
        OnUiHidden();
    }
    else
    {
        ShowMainWindow();
    }
}

void UiApp::SendHostVisibility(bool visible)
{
    lwp::json::Value msg = lwp::json::Value::MakeObject({});
    msg.Set("type", lwp::json::Value::MakeString("hostVisibility"));
    msg.Set("visible", lwp::json::Value::MakeBool(visible));
    SendToUi(msg);
}

void UiApp::HideToTray()
{
    if (!hwnd_)
    {
        return;
    }
    ShowWindow(hwnd_, SW_HIDE);
    OnUiHidden();
    if (!trayHintShown_ && trayAdded_)
    {
        NOTIFYICONDATAW nid{};
        nid.cbSize = sizeof(nid);
        nid.hWnd = hwnd_;
        nid.uID = 1;
        nid.uFlags = NIF_INFO;
        wcscpy_s(nid.szInfoTitle, L"LivaPaper");
        wcscpy_s(nid.szInfo,
                 L"程序仍在后台运行。\n右键托盘图标可暂停壁纸、调节音量或切换壁纸。");
        nid.dwInfoFlags = NIIF_INFO;
        Shell_NotifyIconW(NIM_MODIFY, &nid);
        trayHintShown_ = true;
        log::Info("主窗口关闭：已隐藏到系统托盘");
    }
}

bool UiApp::IsUiEffectivelyVisible() const
{
    return hwnd_ && IsWindowVisible(hwnd_) && !IsIconic(hwnd_);
}

void UiApp::CancelUiReleaseTimer()
{
    if (uiReleaseTimer_ && hwnd_)
    {
        KillTimer(hwnd_, kTimerUiRelease);
    }
    uiReleaseTimer_ = 0;
}

void UiApp::OnUiHidden()
{
    if (closing_)
    {
        return;
    }
    if (uiHidden_)
    {
        return;
    }
    uiHidden_ = true;
    if (webview_)
    {
        SendHostVisibility(false);
        SuspendUiWebView();
    }
    if (thumbTimer_ && hwnd_ && !thumbsBusy_)
    {
        KillTimer(hwnd_, kTimerThumb);
        thumbTimer_ = 0;
    }
    if (webViewInitStarted_ && hwnd_ && !uiReleaseTimer_)
    {
        uiReleaseTimer_ = SetTimer(hwnd_, kTimerUiRelease, kUiReleaseDelayMs, nullptr);
        if (uiReleaseTimer_)
        {
            log::Info("主界面隐藏：UI WebView2 将在 {} 秒后释放以降低内存占用",
                      kUiReleaseDelayMs / 1000);
        }
    }
}

void UiApp::OnUiShown()
{
    if (closing_)
    {
        return;
    }
    uiHidden_ = false;
    CancelUiReleaseTimer();
    if (!webViewInitStarted_)
    {
        if (!webviewFailed_)
        {
            InitWebView();
            EnsureThumbTimer();
        }
        return;
    }
    if (webview_ && !uiSuspendPending_)
    {
        ResumeUiWebView();
        SendHostVisibility(true);
        SendState();
    }
    if (!thumbQueue_.empty() && thumbs_.ready())
    {
        EnsureThumbTimer();
    }
}

void UiApp::SuspendUiWebView()
{
    if (!webview_ || uiSuspended_ || uiSuspendPending_ || closing_)
    {
        return;
    }
    Microsoft::WRL::ComPtr<ICoreWebView2_19> webview19;
    if (SUCCEEDED(webview_.As(&webview19)) && webview19)
    {
        webview19->put_MemoryUsageTargetLevel(COREWEBVIEW2_MEMORY_USAGE_TARGET_LEVEL_LOW);
    }
    Microsoft::WRL::ComPtr<ICoreWebView2_3> webview3;
    if (FAILED(webview_.As(&webview3)) || !webview3)
    {
        return;
    }
    if (controller_)
    {
        controller_->put_IsVisible(FALSE);  // 隐藏期间不渲染；TrySuspend 要求页面不可见
    }
    const std::uint64_t generation = webViewGeneration_;
    uiSuspendPending_ = true;
    const HRESULT hr = webview3->TrySuspend(
        Microsoft::WRL::Callback<ICoreWebView2TrySuspendCompletedHandler>(
            [this, generation](HRESULT result, BOOL succeeded) -> HRESULT {
                if (generation != webViewGeneration_ || closing_)
                {
                    return S_OK;
                }
                uiSuspendPending_ = false;
                if (FAILED(result) || !succeeded)
                {
                    log::Warn("挂起 UI WebView2 失败：hr=0x{:08X} succeeded={}",
                              static_cast<unsigned>(result), succeeded ? 1 : 0);
                    if (!uiHidden_)
                    {
                        ResumeUiWebView();
                        SendHostVisibility(true);
                        SendState();
                    }
                    return S_OK;
                }
                uiSuspended_ = true;
                log::Info("UI WebView2 已挂起（窗口隐藏，降低内存占用）");
                if (!uiHidden_)
                {
                    // 挂起过程中窗口又被打开：立即恢复并同步状态
                    ResumeUiWebView();
                    SendHostVisibility(true);
                    SendState();
                }
                return S_OK;
            })
            .Get());
    if (FAILED(hr))
    {
        uiSuspendPending_ = false;
        log::Warn("发起 UI WebView2 挂起失败：hr=0x{:08X}", static_cast<unsigned>(hr));
    }
}

void UiApp::ResumeUiWebView()
{
    if (!webview_)
    {
        return;
    }
    Microsoft::WRL::ComPtr<ICoreWebView2_19> webview19;
    if (SUCCEEDED(webview_.As(&webview19)) && webview19)
    {
        webview19->put_MemoryUsageTargetLevel(COREWEBVIEW2_MEMORY_USAGE_TARGET_LEVEL_NORMAL);
    }
    if (!uiSuspended_ || uiSuspendPending_)
    {
        return;
    }
    Microsoft::WRL::ComPtr<ICoreWebView2_3> webview3;
    if (SUCCEEDED(webview_.As(&webview3)) && webview3)
    {
        const HRESULT hr = webview3->Resume();
        if (FAILED(hr))
        {
            log::Warn("恢复 UI WebView2 失败：hr=0x{:08X}", static_cast<unsigned>(hr));
        }
        else
        {
            log::Info("UI WebView2 已恢复（窗口显示）");
        }
    }
    if (controller_)
    {
        controller_->put_IsVisible(TRUE);
    }
    uiSuspended_ = false;
}

void UiApp::ReleaseUiWebView()
{
    if (closing_)
    {
        return;
    }
    ++webViewGeneration_;
    uiSuspended_ = false;
    uiSuspendPending_ = false;
    if (thumbTimer_ && hwnd_)
    {
        KillTimer(hwnd_, kTimerThumb);
        thumbTimer_ = 0;
    }
    // 缩略图服务持有同一 WebView2 环境的引用，必须先释放，浏览器进程才能退出
    thumbs_.Shutdown();
    if (webview_)
    {
        if (webMessageToken_.value != 0)
        {
            webview_->remove_WebMessageReceived(webMessageToken_);
            webMessageToken_ = {};
        }
        if (webResourceToken_.value != 0)
        {
            webview_->remove_WebResourceRequested(webResourceToken_);
            webResourceToken_ = {};
        }
        if (navCompletedToken_.value != 0)
        {
            webview_->remove_NavigationCompleted(navCompletedToken_);
            navCompletedToken_ = {};
        }
        if (permissionToken_.value != 0)
        {
            webview_->remove_PermissionRequested(permissionToken_);
            permissionToken_ = {};
        }
        if (newWindowToken_.value != 0)
        {
            webview_->remove_NewWindowRequested(newWindowToken_);
            newWindowToken_ = {};
        }
    }
    if (controller_)
    {
        controller_->Close();
    }
    webview_.Reset();
    controller_.Reset();
    env_.Reset();
    mappedPreviewRoots_.clear();  // 映射随旧 WebView2 实例一起销毁，重建后需重新注册
    webViewInitStarted_ = false;
    uiReady_ = false;
    log::Info("UI WebView2 已释放（窗口隐藏，降低内存占用；主界面再次打开时重建）");
}

void UiApp::ExitApp()
{
    if (thumbsBusy_)
    {
        // 缩略图生成中的等待循环还在嵌套消息泵里，等它结束再退出，避免销毁它正在使用的窗口
        pendingExit_ = true;
        return;
    }
    exiting_ = true;
    coreShutdown_ = true;
    SaveNow();
    if (hwnd_)
    {
        DestroyWindow(hwnd_);
    }
}

// ============================================================================
//  WebView2
// ============================================================================

void UiApp::InitWebView()
{
    if (closing_ || webViewInitStarted_ || webviewFailed_)
    {
        return;
    }
    if (!std::filesystem::is_regular_file(paths_.uiDir / L"index.html"))
    {
        OnWebViewFatal("找不到界面资源：" + WideToUtf8((paths_.uiDir / L"index.html").wstring()));
        return;
    }
    webViewInitStarted_ = true;
    ++webViewGeneration_;
    const std::uint64_t generation = webViewGeneration_;

    Microsoft::WRL::ComPtr<CoreWebView2EnvironmentOptions> options =
        Microsoft::WRL::Make<CoreWebView2EnvironmentOptions>();
    // --disable-features=msSmartScreenProtection：WebView2/Edge 的 SmartScreen 导航节流
    // 会对本地虚拟主机（livapaper.local / pkg-*.livapaper.local）做在线检查，
    // 网络受限时每次导航固定等待约 2 秒才提交页面（预览与界面都被拖慢）。
    // 界面页与预览壁纸均为本地可信资源，关闭该检查可让页面即时加载。
    std::wstring browserArgs =
        L"--autoplay-policy=no-user-gesture-required "
        L"--disable-features=msSmartScreenProtection";
    wchar_t portBuf[16];
    DWORD portLen = GetEnvironmentVariableW(L"LIVAPAPER_UI_DEBUG_PORT", portBuf, 16);
    if (portLen == 0)
    {
        portLen = GetEnvironmentVariableW(L"MSLWP_UI_DEBUG_PORT", portBuf, 16);
    }
    if (portLen > 0 && portLen < 16)
    {
        browserArgs += L" --remote-debugging-port=";
        browserArgs += portBuf;
        log::Info("UI 调试端口已开启：{}", WideToUtf8(portBuf));
    }
    if (options)
    {
        options->put_AdditionalBrowserArguments(browserArgs.c_str());
    }

    const std::wstring userDataFolder = paths_.webviewDataDir.wstring();
    log::Info("创建 UI WebView2 环境（用户数据目录：{}，调试工具={}）",
              WideToUtf8(userDataFolder), devToolsEnabled_ ? "开" : "关");
    const HRESULT hr = CreateCoreWebView2EnvironmentWithOptions(
        nullptr, userDataFolder.c_str(), options.Get(),
        Microsoft::WRL::Callback<ICoreWebView2CreateCoreWebView2EnvironmentCompletedHandler>(
            [this, generation](HRESULT result,
                               ICoreWebView2Environment* createdEnv) -> HRESULT {
                if (closing_ || generation != webViewGeneration_)
                {
                    return S_OK;
                }
                if (FAILED(result) || !createdEnv)
                {
                    OnWebViewFatal(std::format("WebView2 环境创建失败（hr=0x{:08X}）",
                                               static_cast<unsigned>(result)));
                    return S_OK;
                }
                env_ = createdEnv;
                log::Info("UI WebView2 环境就绪");
                thumbs_.Init(env_, paths_.uiDir, paths_.thumbCacheDir);

                const HRESULT controllerHr = env_->CreateCoreWebView2Controller(
                    hwnd_,
                    Microsoft::WRL::Callback<
                        ICoreWebView2CreateCoreWebView2ControllerCompletedHandler>(
                        [this, generation](HRESULT controllerResult,
                                           ICoreWebView2Controller* controller) -> HRESULT {
                            if (closing_ || generation != webViewGeneration_)
                            {
                                if (controller)
                                {
                                    controller->Close();
                                }
                                return S_OK;
                            }
                            if (FAILED(controllerResult) || !controller)
                            {
                                OnWebViewFatal(std::format(
                                    "WebView2 控制器创建失败（hr=0x{:08X}）",
                                    static_cast<unsigned>(controllerResult)));
                                return S_OK;
                            }
                            OnWebViewReady(controller);
                            return S_OK;
                        })
                        .Get());
                if (FAILED(controllerHr))
                {
                    OnWebViewFatal(std::format("发起 WebView2 控制器创建失败（hr=0x{:08X}）",
                                               static_cast<unsigned>(controllerHr)));
                }
                return S_OK;
            })
            .Get());
    if (FAILED(hr))
    {
        OnWebViewFatal(std::format("发起 WebView2 环境创建失败（hr=0x{:08X}）",
                                   static_cast<unsigned>(hr)));
    }
}

void UiApp::OnWebViewFatal(const std::string& message)
{
    webviewFailed_ = true;
    webViewInitStarted_ = false;
    log::Error("UI WebView2 不可用：{}", message);
    if (!closing_ && hwnd_)
    {
        const std::wstring text = L"LivaPaper 界面加载失败：\n" + Utf8ToWide(message) +
                                  L"\n\n请确认系统已安装 Microsoft Edge WebView2 Runtime。\n"
                                  L"（托盘图标与右键菜单仍可使用）";
        MessageBoxW(hwnd_, text.c_str(), L"LivaPaper", MB_ICONERROR | MB_OK);
    }
}

void UiApp::OnWebViewReady(Microsoft::WRL::ComPtr<ICoreWebView2Controller> controller)
{
    controller_ = std::move(controller);
    controller_->get_CoreWebView2(&webview_);
    if (!webview_)
    {
        OnWebViewFatal("无法获取 ICoreWebView2 接口");
        return;
    }
    SetupWebView();
    if (uiHidden_)
    {
        // 极端情况：环境就绪前窗口已被隐藏，立即挂起等待显示
        SuspendUiWebView();
    }
}

void UiApp::SetupWebView()
{
    // 界面页是受信任的本地页面；为了原型观感禁用右键菜单/状态栏/缩放/脚本对话框
    Microsoft::WRL::ComPtr<ICoreWebView2Settings> settings;
    if (SUCCEEDED(webview_->get_Settings(&settings)) && settings)
    {
        settings->put_AreDefaultContextMenusEnabled(FALSE);
        settings->put_AreDevToolsEnabled(devToolsEnabled_ ? TRUE : FALSE);
        settings->put_IsStatusBarEnabled(FALSE);
        settings->put_IsZoomControlEnabled(FALSE);
        settings->put_AreDefaultScriptDialogsEnabled(FALSE);
        Microsoft::WRL::ComPtr<ICoreWebView2Settings3> settings3;
        if (SUCCEEDED(settings.As(&settings3)) && settings3)
        {
            settings3->put_AreBrowserAcceleratorKeysEnabled(devToolsEnabled_ ? TRUE : FALSE);
        }
    }

    ResizeWebViewToClient();
    controller_->put_IsVisible(TRUE);

    // 允许从系统资源管理器拖放文件进来（页面自己处理 dragover/drop 并用
    // chrome.webview.postMessageWithAdditionalObjects 把 File 对象交给宿主读取真实路径）
    {
        Microsoft::WRL::ComPtr<ICoreWebView2Controller4> controller4;
        if (SUCCEEDED(controller_.As(&controller4)) && controller4)
        {
            const HRESULT dropHr = controller4->put_AllowExternalDrop(TRUE);
            if (FAILED(dropHr))
            {
                log::Warn("设置 AllowExternalDrop 失败：hr=0x{:08X}", static_cast<unsigned>(dropHr));
            }
        }
    }

    Microsoft::WRL::ComPtr<ICoreWebView2_3> webview3;
    if (SUCCEEDED(webview_.As(&webview3)) && webview3)
    {
        const HRESULT mapHr = webview3->SetVirtualHostNameToFolderMapping(
            L"livapaper.local", paths_.uiDir.c_str(),
            COREWEBVIEW2_HOST_RESOURCE_ACCESS_KIND_DENY_CORS);
        if (FAILED(mapHr))
        {
            log::Warn("映射 UI 虚拟主机失败：hr=0x{:08X}", static_cast<unsigned>(mapHr));
        }
    }
    else
    {
        log::Warn("当前 WebView2 不支持虚拟主机映射（需要 ICoreWebView2_3）");
    }

    webview_->add_WebMessageReceived(
        Microsoft::WRL::Callback<ICoreWebView2WebMessageReceivedEventHandler>(
            [this](ICoreWebView2*, ICoreWebView2WebMessageReceivedEventArgs* args) -> HRESULT {
                if (closing_ || !args)
                {
                    return S_OK;
                }
                std::string text;
                LPWSTR json = nullptr;
                if (SUCCEEDED(args->get_WebMessageAsJson(&json)) && json)
                {
                    text = WideToUtf8(json);
                    CoTaskMemFree(json);
                }
                // postMessageWithAdditionalObjects 携带的 File 对象 → 真实本地路径（拖放导入用）
                std::vector<std::filesystem::path> droppedFiles;
                Microsoft::WRL::ComPtr<ICoreWebView2WebMessageReceivedEventArgs2> args2;
                if (SUCCEEDED(args->QueryInterface(IID_PPV_ARGS(&args2))) && args2)
                {
                    Microsoft::WRL::ComPtr<ICoreWebView2ObjectCollectionView> objects;
                    if (SUCCEEDED(args2->get_AdditionalObjects(&objects)) && objects)
                    {
                        UINT32 count = 0;
                        if (SUCCEEDED(objects->get_Count(&count)))
                        {
                            droppedFiles.reserve(count);
                            for (UINT32 i = 0; i < count; ++i)
                            {
                                Microsoft::WRL::ComPtr<IUnknown> object;
                                if (FAILED(objects->GetValueAtIndex(i, &object)) || !object)
                                {
                                    continue;
                                }
                                Microsoft::WRL::ComPtr<ICoreWebView2File> file;
                                if (SUCCEEDED(object.As(&file)) && file)
                                {
                                    LPWSTR path = nullptr;
                                    if (SUCCEEDED(file->get_Path(&path)) && path)
                                    {
                                        droppedFiles.emplace_back(std::wstring(path));
                                        CoTaskMemFree(path);
                                    }
                                }
                            }
                        }
                    }
                }
                if (!text.empty() || !droppedFiles.empty())
                {
                    OnWebMessage(text, droppedFiles);
                }
                return S_OK;
            })
            .Get(),
        &webMessageToken_);

    webview_->AddWebResourceRequestedFilter(L"https://thumb.livapaper.local/*",
                                            COREWEBVIEW2_WEB_RESOURCE_CONTEXT_ALL);
    webview_->add_WebResourceRequested(
        Microsoft::WRL::Callback<ICoreWebView2WebResourceRequestedEventHandler>(
            [this](ICoreWebView2*, ICoreWebView2WebResourceRequestedEventArgs* args) -> HRESULT {
                if (!closing_ && args)
                {
                    OnWebResourceRequested(args);
                }
                return S_OK;
            })
            .Get(),
        &webResourceToken_);

    webview_->add_NavigationCompleted(
        Microsoft::WRL::Callback<ICoreWebView2NavigationCompletedEventHandler>(
            [this](ICoreWebView2*, ICoreWebView2NavigationCompletedEventArgs* args) -> HRESULT {
                BOOL success = FALSE;
                COREWEBVIEW2_WEB_ERROR_STATUS status = COREWEBVIEW2_WEB_ERROR_STATUS_UNKNOWN;
                if (args)
                {
                    args->get_IsSuccess(&success);
                    args->get_WebErrorStatus(&status);
                }
                if (success)
                {
                    log::Info("UI 页面加载完成：https://livapaper.local/index.html");
                }
                else
                {
                    log::Warn("UI 页面加载失败：WebErrorStatus={}", static_cast<int>(status));
                }
                return S_OK;
            })
            .Get(),
        &navCompletedToken_);

    // 实时预览：注入子帧桥接脚本 + 为每个壁纸包映射独立虚拟主机
    InjectPreviewBridgeScript();
    mappedPreviewRoots_.clear();  // 新 WebView2 实例没有任何虚拟主机映射，必须全部重新注册
    AddPreviewHostMappings();

    // 界面页内的预览壁纸视为不可信内容：拒绝一切 WebView2 权限请求与新窗口
    permissionToken_ = {};
    webview_->add_PermissionRequested(
        Microsoft::WRL::Callback<ICoreWebView2PermissionRequestedEventHandler>(
            [](ICoreWebView2*, ICoreWebView2PermissionRequestedEventArgs* args) -> HRESULT {
                if (args)
                {
                    args->put_State(COREWEBVIEW2_PERMISSION_STATE_DENY);
                }
                return S_OK;
            })
            .Get(),
        &permissionToken_);
    newWindowToken_ = {};
    webview_->add_NewWindowRequested(
        Microsoft::WRL::Callback<ICoreWebView2NewWindowRequestedEventHandler>(
            [](ICoreWebView2*, ICoreWebView2NewWindowRequestedEventArgs* args) -> HRESULT {
                if (args)
                {
                    args->put_Handled(TRUE);
                }
                return S_OK;
            })
            .Get(),
        &newWindowToken_);

    const std::wstring url = L"https://livapaper.local/index.html";
    const HRESULT navHr = webview_->Navigate(url.c_str());
    if (FAILED(navHr))
    {
        log::Error("UI 页面导航失败：hr=0x{:08X}", static_cast<unsigned>(navHr));
    }
}

void UiApp::OnWebResourceRequested(ICoreWebView2WebResourceRequestedEventArgs* args)
{
    Microsoft::WRL::ComPtr<ICoreWebView2WebResourceRequest> request;
    if (FAILED(args->get_Request(&request)) || !request)
    {
        return;
    }
    LPWSTR uriRaw = nullptr;
    if (FAILED(request->get_Uri(&uriRaw)) || !uriRaw)
    {
        return;
    }
    std::wstring uri = uriRaw;
    CoTaskMemFree(uriRaw);

    constexpr std::wstring_view kPrefix = L"https://thumb.livapaper.local/";
    if (uri.rfind(kPrefix, 0) != 0)
    {
        return;
    }
    std::wstring rest = uri.substr(kPrefix.size());
    const std::size_t queryPos = rest.find_first_of(L"?#");
    if (queryPos != std::wstring::npos)
    {
        rest.resize(queryPos);
    }
    const std::string token = WideToUtf8(rest);

    Microsoft::WRL::ComPtr<ICoreWebView2WebResourceResponse> response;
    const auto it = thumbTokenPaths_.find(token);
    Microsoft::WRL::ComPtr<IStream> stream;
    if (it != thumbTokenPaths_.end() && env_)
    {
        const HRESULT streamHr = SHCreateStreamOnFileEx(
            it->second.c_str(), STGM_READ | STGM_SHARE_DENY_WRITE, FILE_ATTRIBUTE_NORMAL, FALSE,
            nullptr, &stream);
        if (SUCCEEDED(streamHr) && stream)
        {
            const std::string type = ContentTypeForPath(it->second);
            const std::wstring headers = L"Content-Type: " + Utf8ToWide(type) +
                                         L"\r\nCache-Control: no-store\r\n";
            if (SUCCEEDED(env_->CreateWebResourceResponse(stream.Get(), 200, L"OK",
                                                          headers.c_str(), &response)) &&
                response)
            {
                args->put_Response(response.Get());
                return;
            }
        }
    }
    if (env_ &&
        SUCCEEDED(env_->CreateWebResourceResponse(nullptr, 404, L"Not Found", L"", &response)) &&
        response)
    {
        args->put_Response(response.Get());
    }
}

void UiApp::SendToUi(const lwp::json::Value& message)
{
    SendToUiRaw(lwp::json::Serialize(message));
}

void UiApp::SendToUiRaw(const std::string& json)
{
    if (!webview_ || closing_ || uiSuspended_ || uiSuspendPending_)
    {
        return;
    }
    const std::wstring wide = Utf8ToWide(json);
    const HRESULT hr = webview_->PostWebMessageAsJson(wide.c_str());
    if (FAILED(hr))
    {
        log::Warn("向 UI 发送消息失败：hr=0x{:08X}", static_cast<unsigned>(hr));
    }
}

void UiApp::SendState()
{
    lwp::json::Value msg = lwp::json::Value::MakeObject({});
    msg.Set("type", lwp::json::Value::MakeString("state"));
    msg.Set("state", BuildStateValue());
    SendToUi(msg);
}

void UiApp::SendCurrent()
{
    lwp::json::Value msg = lwp::json::Value::MakeObject({});
    msg.Set("type", lwp::json::Value::MakeString("current"));
    msg.Set("current", BuildCurrentValue());
    SendToUi(msg);
}

void UiApp::SendThumbnailMessage(const std::wstring& id)
{
    lwp::json::Value msg = lwp::json::Value::MakeObject({});
    msg.Set("type", lwp::json::Value::MakeString("thumbnail"));
    msg.Set("id", lwp::json::Value::MakeString(WideToUtf8(id)));
    const auto it = runtime_.find(id);
    const std::string status = it != runtime_.end() ? it->second.thumbStatus : "error";
    msg.Set("status", lwp::json::Value::MakeString(status));
    if (it != runtime_.end() && status == "ready" && !it->second.thumbUrl.empty())
    {
        msg.Set("url", lwp::json::Value::MakeString(it->second.thumbUrl));
    }
    else
    {
        msg.Set("url", lwp::json::Value{});
    }
    SendToUi(msg);
}

void UiApp::SendToast(const std::string& message, const std::string& level)
{
    if (!uiReady_)
    {
        pendingToasts_.push_back((level == "error" ? "e:" : "i:") + message);
        if (pendingToasts_.size() > 8)
        {
            pendingToasts_.erase(pendingToasts_.begin());
        }
        return;
    }
    lwp::json::Value msg = lwp::json::Value::MakeObject({});
    msg.Set("type", lwp::json::Value::MakeString("toast"));
    msg.Set("level", lwp::json::Value::MakeString(level));
    msg.Set("message", lwp::json::Value::MakeString(message));
    SendToUi(msg);
}

lwp::json::Value UiApp::BuildCurrentValue() const
{
    using lwp::json::Value;
    Value cur = Value::MakeObject({});
    cur.Set("appliedId", Value::MakeString(WideToUtf8(store_.appliedId())));
    cur.Set("paused", Value::MakeBool(store_.paused()));
    cur.Set("playbackPaused",
            Value::MakeBool(hasCoreStatus_ ? coreAggregatePaused_ : store_.paused()));
    Value reasons = Value::MakeArray({});
    if (hasCoreStatus_)
    {
        for (const std::string& reason : coreReasons_)
        {
            reasons.Push(Value::MakeString(reason));
        }
    }
    else if (store_.paused())
    {
        reasons.Push(Value::MakeString("user"));
    }
    cur.Set("reasons", std::move(reasons));
    cur.Set("volume", Value::MakeNumber(store_.volume()));
    cur.Set("muted", Value::MakeBool(store_.muted()));
    return cur;
}

lwp::json::Value UiApp::BuildStateValue() const
{
    using lwp::json::Value;
    Value state = Value::MakeObject({});
    state.Set("theme", Value::MakeString(store_.theme()));
    state.Set("current", BuildCurrentValue());

    Value app = Value::MakeObject({});
    app.Set("name", Value::MakeString("LivaPaper"));
    app.Set("version", Value::MakeString("0.1.0"));
    app.Set("prototype", Value::MakeBool(true));
    app.Set("userWallpapers", Value::MakeString(WideToUtf8(paths_.userWallpapers.wstring())));
    app.Set("builtinWallpapers",
            Value::MakeString(WideToUtf8(paths_.builtinWallpapers.wstring())));
    app.Set("fpsLimit", Value::MakeNumber(store_.fpsLimit()));
    app.Set("autostart", Value::MakeBool(autostartEnabled_));
    app.Set("coreRunning", Value::MakeBool(coreClient_.Running()));
    app.Set("coreConnected", Value::MakeBool(hasCoreStatus_));
    state.Set("app", std::move(app));

    Value wallpapers = Value::MakeArray({});
    for (const LibraryItem& item : store_.Items())
    {
        const lwp::core::WallpaperPackage& pkg = item.pkg;
        Value o = Value::MakeObject({});
        o.Set("id", Value::MakeString(WideToUtf8(pkg.id)));
        o.Set("title", Value::MakeString(WideToUtf8(pkg.title)));
        o.Set("type", Value::MakeString(WideToUtf8(pkg.type)));
        const wchar_t* typeLabel = pkg.type == L"video" ? L"视频"
                                   : pkg.type == L"web" ? L"Web"
                                   : pkg.type == L"image" ? L"图片"
                                   : pkg.type == L"gif" ? L"动图"
                                                        : L"未知";
        o.Set("typeLabel", Value::MakeString(WideToUtf8(typeLabel)));
        const wchar_t* previewKind = (pkg.type == L"image" || pkg.type == L"gif") ? L"image"
                                     : pkg.type == L"video" ? L"video"
                                                            : L"web";
        o.Set("previewKind", Value::MakeString(WideToUtf8(previewKind)));
        o.Set("entry", Value::MakeString(WideToUtf8(pkg.entry)));
        o.Set("userLibrary", Value::MakeBool(item.userLibrary));
        o.Set("addedAt", Value::MakeNumber(static_cast<double>(item.addedAtMs)));
        o.Set("favorite", Value::MakeBool(store_.IsFavorite(pkg.id)));

        Value perms = Value::MakeArray({});
        for (const std::wstring& p : pkg.permissions)
        {
            perms.Push(Value::MakeString(WideToUtf8(p)));
        }
        o.Set("permissions", std::move(perms));

        // 过滤分类：图片/动图 / 视频（含 web 页里的视频内容）/ Web / 交互型 / 音频响应
        Value cats = Value::MakeArray({});
        if (pkg.type == L"image" || pkg.type == L"gif")
        {
            cats.Push(Value::MakeString("image"));
        }
        bool hasVideo = pkg.type == L"video";
        if (!hasVideo && pkg.type == L"web")
        {
            for (const std::wstring& rel : pkg.requiredFiles)
            {
                if (IsVideoExtension(LowerExt(std::filesystem::path(rel))))
                {
                    hasVideo = true;
                    break;
                }
            }
        }
        if (hasVideo)
        {
            cats.Push(Value::MakeString("video"));
        }
        if (pkg.type == L"web")
        {
            cats.Push(Value::MakeString("web"));
        }
        if (pkg.HasPermission(L"pointer") || pkg.HasPermission(L"keyboard") ||
            pkg.HasPermission(L"microphone"))
        {
            cats.Push(Value::MakeString("interactive"));
        }
        if (pkg.HasPermission(L"system-audio"))
        {
            cats.Push(Value::MakeString("audio"));
        }
        o.Set("categories", std::move(cats));

        // 缩略图状态
        const auto rtIt = runtime_.find(pkg.id);
        std::string status = "pending";
        std::string url;
        if (rtIt != runtime_.end())
        {
            status = rtIt->second.thumbStatus;
            if (status == "ready")
            {
                url = rtIt->second.thumbUrl;
            }
            else if (status == "error")
            {
                status = "error";
            }
        }
        o.Set("thumbStatus", Value::MakeString(status));
        if (!url.empty())
        {
            o.Set("thumbUrl", Value::MakeString(url));
        }
        else
        {
            o.Set("thumbUrl", Value{});
        }

        // 属性定义
        Value props = Value::MakeArray({});
        for (const lwp::core::PropertyDefinition& def : pkg.properties)
        {
            Value d = Value::MakeObject({});
            d.Set("key", Value::MakeString(def.key));
            d.Set("type", Value::MakeString(def.type));
            d.Set("label", Value::MakeString(def.label));
            d.Set("default", def.defaultValue);
            if (def.type == "slider")
            {
                d.Set("min", Value::MakeNumber(def.min));
                d.Set("max", Value::MakeNumber(def.max));
                d.Set("step", Value::MakeNumber(def.step));
            }
            if (def.type == "dropdown")
            {
                Value opts = Value::MakeArray({});
                for (const auto& [value, label] : def.options)
                {
                    Value op = Value::MakeObject({});
                    op.Set("label", Value::MakeString(label));
                    op.Set("value", Value::MakeString(value));
                    opts.Push(std::move(op));
                }
                d.Set("options", std::move(opts));
            }
            props.Push(std::move(d));
        }
        o.Set("properties", std::move(props));
        o.Set("values", store_.ValuesFor(item));
        o.Set("previewUrl", Value::MakeString(BuildPreviewUrl(item)));
        wallpapers.Push(std::move(o));
    }
    state.Set("wallpapers", std::move(wallpapers));
    return state;
}

// ============================================================================
//  UI 消息处理
// ============================================================================

void UiApp::OnWebMessage(const std::string& jsonText,
                         const std::vector<std::filesystem::path>& droppedFiles)
{
    lwp::json::Value root;
    lwp::json::ParseError err;
    if (!lwp::json::Parse(jsonText, root, &err) || !root.IsObject())
    {
        if (!droppedFiles.empty())
        {
            ImportDroppedFiles(droppedFiles);
            return;
        }
        log::Warn("UI 消息解析失败（{}）：{}", err.message,
                  jsonText.substr(0, 160));
        return;
    }
    const std::string* typePtr = StringField(root, "type");
    if (!typePtr)
    {
        return;
    }
    const std::string type = *typePtr;

    if (type == "ready")
    {
        if (!uiReady_)
        {
            uiReady_ = true;
            log::Info("UI 页面就绪，下发初始状态");
        }
        SendState();
        // 同步真实窗口可见性：--autostart 隐藏启动或窗口已隐藏时暂停预览 iframe 动画
        SendHostVisibility(hwnd_ && IsWindowVisible(hwnd_) && !IsIconic(hwnd_));
        if (!pendingToasts_.empty())
        {
            auto toasts = std::move(pendingToasts_);
            pendingToasts_.clear();
            for (const std::string& entry : toasts)
            {
                const bool isError = entry.rfind("e:", 0) == 0;
                SendToast(entry.size() > 2 ? entry.substr(2) : std::string(),
                          isError ? "error" : "info");
            }
        }
        return;
    }
    if (type == "applyWallpaper")
    {
        if (const std::string* id = StringField(root, "id"))
        {
            ApplyWallpaper(Utf8ToWide(*id));
        }
        return;
    }
    if (type == "setPaused")
    {
        if (const lwp::json::Value* v = Field(root, "paused"); v && v->IsBool())
        {
            SetPausedState(v->BoolValue());
        }
        return;
    }
    if (type == "setMuted")
    {
        if (const lwp::json::Value* v = Field(root, "muted"); v && v->IsBool())
        {
            SetMutedState(v->BoolValue());
        }
        return;
    }
    if (type == "setVolume")
    {
        if (const lwp::json::Value* v = Field(root, "volume"); v && v->IsNumber())
        {
            SetVolumeState(static_cast<int>(std::lround(v->NumberValue())));
        }
        return;
    }
    if (type == "setTheme")
    {
        if (const std::string* theme = StringField(root, "theme"))
        {
            SetThemeState(*theme);
        }
        return;
    }
    if (type == "setProperty")
    {
        const std::string* id = StringField(root, "wallpaperId");
        const std::string* key = StringField(root, "key");
        const lwp::json::Value* value = Field(root, "value");
        if (!id || !key || !value)
        {
            return;
        }
        LibraryItem* item = store_.Find(Utf8ToWide(*id));
        if (!item)
        {
            return;
        }
        if (store_.SetPropertyValue(*item, *key, *value))
        {
            ScheduleSave();
            log::Info("属性更新：{}.{} = {}", *id, *key, ValueToDebugString(*value));
            lwp::json::Value cmd = lwp::json::Value::MakeObject({});
            cmd.Set("type", lwp::json::Value::MakeString("setProperty"));
            cmd.Set("wallpaperId", lwp::json::Value::MakeString(*id));
            cmd.Set("key", lwp::json::Value::MakeString(*key));
            cmd.Set("value", *value);
            SendCoreCommand(cmd);
        }
        return;
    }
    if (type == "pickFile")
    {
        const std::string* id = StringField(root, "wallpaperId");
        const std::string* key = StringField(root, "key");
        if (id && key)
        {
            PickPropertyFile(Utf8ToWide(*id), *key);
        }
        return;
    }
    if (type == "importWallpaper")
    {
        ImportWallpaperDialog();
        return;
    }
    if (type == "importDroppedFiles")
    {
        ImportDroppedFiles(droppedFiles);
        return;
    }
    if (type == "toggleFavorite")
    {
        if (const std::string* id = StringField(root, "id"))
        {
            ToggleFavorite(Utf8ToWide(*id));
        }
        return;
    }
    if (type == "deleteWallpaper")
    {
        if (const std::string* id = StringField(root, "id"))
        {
            DeleteWallpaper(Utf8ToWide(*id));
        }
        return;
    }
    if (type == "importWallpaperFolder")
    {
        ImportWallpaperFolderDialog();
        return;
    }
    if (type == "changeLibraryDir")
    {
        ChangeLibraryDirDialog();
        return;
    }
    if (type == "renameWallpaper")
    {
        const std::string* id = StringField(root, "id");
        const std::string* title = StringField(root, "title");
        if (!id || !title)
        {
            return;
        }
        std::string error;
        if (!store_.RenameWallpaper(Utf8ToWide(*id), Utf8ToWide(*title), error))
        {
            SendToast("重命名失败：" + error, "error");
            return;
        }
        ScheduleSave();
        SendState();
        UpdateTrayTooltip();
        const LibraryItem* item = store_.Find(Utf8ToWide(*id));
        const std::string display = item ? WideToUtf8(item->pkg.title) : *title;
        log::Info("壁纸重命名：{} → {}", *id, display);
        SendToast("已重命名壁纸：" + display);
        return;
    }
    if (type == "setFpsLimit")
    {
        const lwp::json::Value* v = Field(root, "fps");
        if (!v || !v->IsNumber())
        {
            return;
        }
        const int fps = static_cast<int>(std::lround(v->NumberValue()));
        if (!store_.SetFpsLimit(fps))
        {
            SendToast("不支持的帧率设置", "error");
            return;
        }
        ScheduleSave();
        log::Info("帧率上限设置：{}", fps > 0 ? std::format("{} fps", fps) : std::string("不限"));
        lwp::json::Value cmd = lwp::json::Value::MakeObject({});
        cmd.Set("type", lwp::json::Value::MakeString("setFpsLimit"));
        cmd.Set("fps", lwp::json::Value::MakeNumber(fps));
        SendCoreCommand(cmd);
        SendState();
        return;
    }
    if (type == "rescan")
    {
        RescanLibrary();
        return;
    }
    if (type == "setAutostart")
    {
        if (const lwp::json::Value* v = Field(root, "enabled"); v && v->IsBool())
        {
            HandleSetAutostart(v->BoolValue());
        }
        return;
    }
    if (type == "openLibraryFolder")
    {
        std::error_code ec;
        std::filesystem::create_directories(paths_.userWallpapers, ec);
        ShellExecuteW(hwnd_, L"open", paths_.userWallpapers.c_str(), nullptr, nullptr,
                      SW_SHOWNORMAL);
        return;
    }
    if (type == "hideToTray")
    {
        HideToTray();
        return;
    }
    if (type == "quit")
    {
        ExitApp();
        return;
    }
    log::Warn("忽略未知的 UI 消息类型：{}", type);
}

// ============================================================================
//  壁纸库与缩略图
// ============================================================================

std::string UiApp::ThumbCacheKey(const LibraryItem& item) const
{
    std::uint64_t hash = 1469598103934665603ULL;
    auto mix = [&](std::string_view s) {
        for (const unsigned char c : s)
        {
            hash ^= c;
            hash *= 1099511628211ULL;
        }
    };
    mix(WideToUtf8(item.pkg.root.wstring()));
    mix("|");
    mix(WideToUtf8(item.pkg.type));
    mix("|");
    mix(WideToUtf8(item.pkg.entry));
    mix("|");
    mix(WideToUtf8(item.pkg.thumbnail));
    std::error_code ec;
    auto mixTime = [&](const std::filesystem::path& p) {
        const auto ft = std::filesystem::last_write_time(p, ec);
        if (!ec)
        {
            mix("|");
            mix(std::to_string(ft.time_since_epoch().count()));
        }
        ec.clear();
    };
    mixTime(item.dir / L"wallpaper.json");
    mixTime(item.pkg.EntryPath());
    if (!item.pkg.thumbnail.empty())
    {
        mixTime(item.pkg.Resolve(item.pkg.thumbnail));
    }
    return std::format("{:016x}", hash);
}

std::string UiApp::MakeThumbUrl(const std::string& token, const std::string& cacheKey) const
{
    return "https://thumb.livapaper.local/" + token + "?v=" + cacheKey;
}

void UiApp::RebuildThumbnailPlan()
{
    ++thumbEpoch_;
    thumbQueue_.clear();
    runtime_.clear();
    thumbTokenPaths_.clear();

    for (const LibraryItem& item : store_.Items())
    {
        ItemRuntime rt;
        rt.cacheKey = ThumbCacheKey(item);
        const std::filesystem::path cacheFile =
            paths_.thumbCacheDir / (SanitizeFileStem(item.pkg.id) + "_" + rt.cacheKey + ".jpg");
        const std::string token = ThumbTokenFor(item.pkg.id);
        bool queued = false;

        // 1) 壁纸包自带 thumbnail：SVG 直接用；光栅图先查缩放缓存，没有就排入 WIC 缩放任务
        if (!item.pkg.thumbnail.empty())
        {
            const std::filesystem::path src = item.pkg.Resolve(item.pkg.thumbnail);
            std::error_code ec;
            if (std::filesystem::is_regular_file(src, ec))
            {
                if (LowerExt(src) == L".svg")
                {
                    rt.thumbStatus = "ready";
                    rt.thumbFile = src;
                }
                else if (std::filesystem::is_regular_file(cacheFile, ec))
                {
                    rt.thumbStatus = "ready";
                    rt.thumbFile = cacheFile;
                }
                else
                {
                    rt.thumbStatus = "pending";
                    ThumbJob job;
                    job.kind = ThumbJob::Kind::Provided;
                    job.id = item.pkg.id;
                    job.source = src;
                    job.cacheFile = cacheFile;
                    job.epoch = thumbEpoch_;
                    thumbQueue_.push_back(std::move(job));
                    queued = true;
                }
            }
        }

        // 2) 包内没有缩略图（或文件缺失）：查自动生成缓存，没有就排入抓图任务
        if (rt.thumbStatus != "ready" && !queued)
        {
            std::error_code ec;
            if (std::filesystem::is_regular_file(cacheFile, ec))
            {
                rt.thumbStatus = "ready";
                rt.thumbFile = cacheFile;
            }
            else
            {
                rt.thumbStatus = "pending";
                ThumbJob job;
                job.kind = ThumbJob::Kind::Generate;
                job.id = item.pkg.id;
                job.cacheFile = cacheFile;
                job.request.packageRoot = item.pkg.root.wstring();
                job.request.type = item.pkg.type;
                job.request.entry = item.pkg.entry;
                job.epoch = thumbEpoch_;
                thumbQueue_.push_back(std::move(job));
                queued = true;
            }
        }

        if (rt.thumbStatus == "ready")
        {
            rt.thumbUrl = MakeThumbUrl(token, rt.cacheKey);
            thumbTokenPaths_[token] = rt.thumbFile;
        }
        runtime_[item.pkg.id] = std::move(rt);
    }

    std::size_t readyCount = 0;
    for (const auto& [id, rt] : runtime_)
    {
        (void)id;
        if (rt.thumbStatus == "ready")
        {
            ++readyCount;
        }
    }
    log::Info("缩略图计划：{}/{} 已就绪，{} 项待处理", readyCount, runtime_.size(),
              thumbQueue_.size());
    if (!thumbQueue_.empty())
    {
        EnsureThumbTimer();
    }
}

void UiApp::EnsureThumbTimer()
{
    if (!thumbTimer_ && hwnd_)
    {
        thumbTimer_ = SetTimer(hwnd_, kTimerThumb, 50, nullptr);
    }
}

void UiApp::ProcessThumbQueue()
{
    if (thumbsBusy_ || closing_)
    {
        return;
    }
    if (uiHidden_)
    {
        if (thumbTimer_ && hwnd_)
        {
            KillTimer(hwnd_, kTimerThumb);
            thumbTimer_ = 0;
        }
        return;
    }
    if (thumbQueue_.empty())
    {
        if (thumbTimer_ && hwnd_)
        {
            KillTimer(hwnd_, kTimerThumb);
            thumbTimer_ = 0;
        }
        return;
    }
    if (!thumbs_.ready())
    {
        return;  // 等 WebView2 环境就绪（Init 里初始化缩略图服务）
    }

    ThumbJob job = std::move(thumbQueue_.front());
    thumbQueue_.pop_front();
    if (job.epoch != thumbEpoch_)
    {
        return;  // 计划已过期（期间重新扫描/导入过）
    }

    thumbsBusy_ = true;
    const std::uint64_t epoch = thumbEpoch_;
    const bool provided = job.kind == ThumbJob::Kind::Provided;
    std::filesystem::path outPath;
    std::string error;
    bool ok = false;
    const ULONGLONG startTick = GetTickCount64();
    if (provided)
    {
        ok = thumbs_.PrepareProvided(job.source, job.cacheFile, outPath, error);
    }
    else
    {
        std::string genError;
        ok = thumbs_.Generate(job.request, job.cacheFile, genError);
        if (ok)
        {
            outPath = job.cacheFile;
            error = genError;
        }
        else
        {
            error = genError;
        }
    }
    const ULONGLONG elapsed = GetTickCount64() - startTick;
    thumbsBusy_ = false;

    if (epoch == thumbEpoch_)
    {
        const auto it = runtime_.find(job.id);
        if (it != runtime_.end())
        {
            if (ok && !outPath.empty())
            {
                it->second.thumbStatus = "ready";
                it->second.thumbFile = outPath;
                const std::string token = ThumbTokenFor(job.id);
                it->second.thumbUrl = MakeThumbUrl(token, it->second.cacheKey);
                thumbTokenPaths_[token] = outPath;
                if (error.empty())
                {
                    log::Info("缩略图就绪：id={} 来源={}（耗时 {}ms）", WideToUtf8(job.id),
                              provided ? "包内缩略图缩放" : "自动截图生成", elapsed);
                }
                else
                {
                    log::Info("缩略图就绪：id={} 来源={}（耗时 {}ms，备注：{}）",
                              WideToUtf8(job.id), provided ? "包内缩略图" : "自动截图生成",
                              elapsed, error);
                }
                SendThumbnailMessage(job.id);
            }
            else
            {
                it->second.thumbStatus = "error";
                log::Warn("缩略图生成失败：id={}（耗时 {}ms）：{}", WideToUtf8(job.id), elapsed,
                          error);
                SendThumbnailMessage(job.id);
            }
        }
    }

    if (pendingExit_)
    {
        ExitApp();
        return;
    }
    if (thumbQueue_.empty() && thumbTimer_ && hwnd_)
    {
        KillTimer(hwnd_, kTimerThumb);
        thumbTimer_ = 0;
    }
}

void UiApp::RescanLibrary()
{
    store_.ScanLibraries(extraLibraries_);
    if (store_.dirty())
    {
        ScheduleSave();
    }
    RebuildThumbnailPlan();
    AddPreviewHostMappings();
    SendState();
    UpdateTrayTooltip();
    log::Info("手动重新扫描壁纸库：共 {} 项", store_.Items().size());
    SendToast("壁纸库已重新扫描，共 " + std::to_string(store_.Items().size()) + " 个壁纸包");
}

// ============================================================================
//  动作
// ============================================================================

void UiApp::ApplyWallpaper(const std::wstring& id)
{
    const LibraryItem* item = store_.Find(id);
    if (!item)
    {
        log::Warn("应用壁纸失败：未找到壁纸 {}", WideToUtf8(id));
        return;
    }
    const bool changed = store_.appliedId() != id;
    store_.ApplyWallpaper(id);
    BroadcastCurrent();
    if (changed)
    {
        log::Info("切换当前壁纸：{}（{}）", WideToUtf8(item->pkg.title), WideToUtf8(id));
        SendToast("已应用壁纸：" + WideToUtf8(item->pkg.title));
        ScheduleSave();
    }
    // 下发到核心壁纸服务：新包会完整切换桌面壁纸；同包仅覆盖属性/音量/暂停
    lwp::json::Value cmd = lwp::json::Value::MakeObject({});
    cmd.Set("type", lwp::json::Value::MakeString("applyWallpaper"));
    cmd.Set("id", lwp::json::Value::MakeString(WideToUtf8(item->pkg.id)));
    cmd.Set("packageRoot", lwp::json::Value::MakeString(WideToUtf8(item->pkg.root.wstring())));
    cmd.Set("values", store_.ValuesFor(*item));
    cmd.Set("volume", lwp::json::Value::MakeNumber(store_.volume()));
    cmd.Set("muted", lwp::json::Value::MakeBool(store_.muted()));
    cmd.Set("userPaused", lwp::json::Value::MakeBool(store_.paused()));
    SendCoreCommand(cmd);
}

void UiApp::ToggleFavorite(const std::wstring& id)
{
    LibraryItem* item = store_.Find(id);
    if (!item)
    {
        log::Warn("收藏失败：未找到壁纸 {}", WideToUtf8(id));
        return;
    }
    const bool favorite = !store_.IsFavorite(id);
    if (!store_.SetFavorite(id, favorite))
    {
        return;
    }
    ScheduleSave();
    log::Info("{}壁纸：{}（{}）", favorite ? "收藏" : "取消收藏", WideToUtf8(item->pkg.title),
              WideToUtf8(id));
    SendState();
}

void UiApp::StartDeleteTimerIfNeeded()
{
    if (!deleteTimer_ && hwnd_)
    {
        deleteTimer_ = SetTimer(hwnd_, kTimerDelete, 120, nullptr);
    }
}

void UiApp::ProcessPendingDeletes()
{
    if (pendingDeletes_.empty())
    {
        if (deleteTimer_ && hwnd_)
        {
            KillTimer(hwnd_, kTimerDelete);
        }
        deleteTimer_ = 0;
        return;
    }
    const ULONGLONG now = GetTickCount64();
    for (auto it = pendingDeletes_.begin(); it != pendingDeletes_.end();)
    {
        bool safe = false;
        if (hasCoreStatus_ && coreAppliedId_ == it->expectedAppliedId)
        {
            safe = true;  // 核心已确认切换到新壁纸/已清除旧壁纸（旧播放器子进程已停止）
        }
        else if (now >= it->deadlineTick)
        {
            safe = true;  // 核心未响应/超时：仍尝试删除（失败会提示文件被占用）
        }
        if (safe)
        {
            PendingDelete pending = std::move(*it);
            it = pendingDeletes_.erase(it);
            FinalizeDeleteWallpaper(std::move(pending));
        }
        else
        {
            ++it;
        }
    }
    if (pendingDeletes_.empty() && deleteTimer_ && hwnd_)
    {
        KillTimer(hwnd_, kTimerDelete);
        deleteTimer_ = 0;
    }
}

void UiApp::FinalizeDeleteWallpaper(PendingDelete pending)
{
    std::string error;
    std::wstring deletedTitle;
    if (!store_.DeleteWallpaper(pending.id, error, deletedTitle))
    {
        log::Warn("删除壁纸失败：{}（{}）：{}", WideToUtf8(pending.title), WideToUtf8(pending.id),
                  error);
        SendToast("删除壁纸失败：" + error, "error");
        SendState();
        return;
    }
    store_.ScanLibraries(extraLibraries_);
    ScheduleSave();
    RebuildThumbnailPlan();
    AddPreviewHostMappings();
    SendState();
    UpdateTrayTooltip();
    log::Info("壁纸已物理删除：{}（{}），原目录={}", WideToUtf8(pending.title),
              WideToUtf8(pending.id), WideToUtf8(pending.dir.wstring()));
    SendToast("已删除壁纸：" + WideToUtf8(pending.title));
}

void UiApp::DeleteWallpaper(const std::wstring& id)
{
    LibraryItem* item = store_.Find(id);
    if (!item)
    {
        log::Warn("删除壁纸失败：未找到壁纸 {}", WideToUtf8(id));
        return;
    }
    for (const PendingDelete& pending : pendingDeletes_)
    {
        if (pending.id == id)
        {
            SendToast("该壁纸正在删除中…");
            return;
        }
    }
    const std::wstring title = item->pkg.title;
    const std::filesystem::path dir = item->dir;
    const bool wasApplied = store_.appliedId() == id;
    const bool fromUserLibrary = item->userLibrary;

    std::wstring text = L"确定要删除壁纸「" + title + L"」吗？\n\n" + dir.wstring() +
                        L"\n\n将从磁盘永久删除该壁纸包目录，且无法恢复。";
    if (wasApplied)
    {
        text += L"\n\n当前正在应用此壁纸：删除后将自动切换到其他壁纸（如无可用壁纸则回退演示动画）。";
    }
    if (!fromUserLibrary)
    {
        text += L"\n\n注意：该壁纸来自内置/附加壁纸库（重新构建/重新提供后可能恢复）。";
    }
    if (MessageBoxW(hwnd_, text.c_str(), L"删除壁纸",
                    MB_YESNO | MB_ICONWARNING | MB_DEFBUTTON2) != IDYES)
    {
        return;
    }

    PendingDelete pending;
    pending.id = id;
    pending.title = title;
    pending.dir = dir;
    pending.deadlineTick = GetTickCount64() + 3500;
    if (!wasApplied)
    {
        pending.expectedAppliedId.clear();
        FinalizeDeleteWallpaper(std::move(pending));
        return;
    }

    // 正在应用：优先切换到其他可用壁纸（默认示例 demo-video 优先），否则清除当前壁纸
    const LibraryItem* fallback = nullptr;
    for (const LibraryItem& candidate : store_.Items())
    {
        if (candidate.pkg.id != id && candidate.pkg.id == L"demo-video")
        {
            bool pendingDelete = false;
            for (const PendingDelete& p : pendingDeletes_)
            {
                if (p.id == candidate.pkg.id)
                {
                    pendingDelete = true;
                    break;
                }
            }
            if (!pendingDelete)
            {
                fallback = &candidate;
                break;
            }
        }
    }
    if (!fallback)
    {
        for (const LibraryItem& candidate : store_.Items())
        {
            if (candidate.pkg.id == id)
            {
                continue;
            }
            bool pendingDelete = false;
            for (const PendingDelete& p : pendingDeletes_)
            {
                if (p.id == candidate.pkg.id)
                {
                    pendingDelete = true;
                    break;
                }
            }
            if (!pendingDelete)
            {
                fallback = &candidate;
                break;
            }
        }
    }
    if (fallback)
    {
        pending.expectedAppliedId = WideToUtf8(fallback->pkg.id);
        pendingDeletes_.push_back(std::move(pending));
        ApplyWallpaper(fallback->pkg.id);
    }
    else
    {
        pending.expectedAppliedId.clear();
        pendingDeletes_.push_back(std::move(pending));
        store_.ClearAppliedWallpaper();
        ScheduleSave();
        BroadcastCurrent();
        lwp::json::Value cmd = lwp::json::Value::MakeObject({});
        cmd.Set("type", lwp::json::Value::MakeString("clearWallpaper"));
        SendCoreCommand(cmd);
    }
    StartDeleteTimerIfNeeded();
}

void UiApp::TogglePause()
{
    SetPausedState(!store_.paused());
}

void UiApp::SetPausedState(bool paused)
{
    const bool changed = store_.paused() != paused;
    store_.SetPaused(paused);
    BroadcastCurrent();
    if (changed)
    {
        log::Info("暂停状态：paused={}", paused ? "true" : "false");
        ScheduleSave();
    }
    lwp::json::Value cmd = lwp::json::Value::MakeObject({});
    cmd.Set("type", lwp::json::Value::MakeString("setPaused"));
    cmd.Set("paused", lwp::json::Value::MakeBool(paused));
    SendCoreCommand(cmd);
}

void UiApp::SetVolumeState(int volume)
{
    volume = std::clamp(volume, 0, 100);
    const bool changed = store_.volume() != volume;
    store_.SetVolume(volume);
    BroadcastCurrent();
    if (changed)
    {
        log::Info("音量调整：{}%", volume);
        ScheduleSave();
    }
    lwp::json::Value cmd = lwp::json::Value::MakeObject({});
    cmd.Set("type", lwp::json::Value::MakeString("setVolume"));
    cmd.Set("volume", lwp::json::Value::MakeNumber(volume));
    SendCoreCommand(cmd);
}

void UiApp::ToggleMute()
{
    SetMutedState(!store_.muted());
}

void UiApp::SetMutedState(bool muted)
{
    const bool changed = store_.muted() != muted;
    store_.SetMuted(muted);
    BroadcastCurrent();
    if (changed)
    {
        log::Info("静音状态：muted={}", muted ? "true" : "false");
        ScheduleSave();
    }
    lwp::json::Value cmd = lwp::json::Value::MakeObject({});
    cmd.Set("type", lwp::json::Value::MakeString("setMuted"));
    cmd.Set("muted", lwp::json::Value::MakeBool(muted));
    SendCoreCommand(cmd);
}

void UiApp::SetThemeState(const std::string& theme)
{
    if (theme != "dark" && theme != "light")
    {
        return;
    }
    const bool changed = store_.theme() != theme;
    store_.SetTheme(theme);
    ApplyWindowTheme();
    lwp::json::Value msg = lwp::json::Value::MakeObject({});
    msg.Set("type", lwp::json::Value::MakeString("theme"));
    msg.Set("theme", lwp::json::Value::MakeString(theme));
    SendToUi(msg);
    if (changed)
    {
        log::Info("主题切换：{}", theme);
        ScheduleSave();
    }
}

void UiApp::BroadcastCurrent()
{
    SendCurrent();
    UpdateTrayTooltip();
}

void UiApp::ScheduleSave()
{
    if (!hwnd_)
    {
        return;
    }
    if (saveTimer_)
    {
        KillTimer(hwnd_, kTimerSave);
    }
    saveTimer_ = SetTimer(hwnd_, kTimerSave, 150, nullptr);
}

void UiApp::SaveNow()
{
    if (saveTimer_ && hwnd_)
    {
        KillTimer(hwnd_, kTimerSave);
        saveTimer_ = 0;
    }
    if (store_.dirty())
    {
        store_.SaveSettings();
    }
}

// ============================================================================
//  导入 / 文件选择
// ============================================================================

void UiApp::ImportWallpaperDialog()
{
    const std::vector<std::filesystem::path> files =
        BrowseForWallpaperFiles(L"选择要导入的壁纸文件（图片 / 动图 / 视频 / HTML）");
    if (files.empty())
    {
        return;
    }
    ImportWallpaperFiles(files);
}

void UiApp::ImportDroppedFiles(const std::vector<std::filesystem::path>& files)
{
    if (files.empty())
    {
        SendToast("未收到可导入的文件", "error");
        return;
    }
    log::Info("拖放导入：收到 {} 个文件", files.size());
    ImportWallpaperFiles(files);
}

void UiApp::ImportWallpaperFiles(const std::vector<std::filesystem::path>& files)
{
    std::vector<std::wstring> successIds;
    std::vector<std::string> failures;
    std::map<std::wstring, bool> htmlDirDecisions;  // 小写目录 → 是否确认整目录导入
    int skipped = 0;

    for (const std::filesystem::path& file : files)
    {
        std::string typeError;
        const std::wstring kind = DetectSingleWallpaperFileType(file, typeError);
        if (kind.empty())
        {
            log::Warn("跳过不支持的文件：{}：{}", WideToUtf8(file.wstring()), typeError);
            failures.push_back(WideToUtf8(file.filename().wstring()) + "：" + typeError);
            continue;
        }

        if (kind == L"web")
        {
            const std::filesystem::path parentDir = file.parent_path();
            std::error_code ec;
            const bool insidePackage =
                std::filesystem::exists(parentDir / L"wallpaper.json", ec);
            if (!insidePackage)
            {
                const std::wstring dirKey = LowerWide(parentDir.wstring());
                auto decision = htmlDirDecisions.find(dirKey);
                if (decision == htmlDirDecisions.end())
                {
                    const ImportFolderStats stats = AnalyzeImportFolder(parentDir);
                    const bool confirmed = ConfirmHtmlFolderImport(hwnd_, parentDir, stats);
                    decision = htmlDirDecisions.emplace(dirKey, confirmed).first;
                }
                if (!decision->second)
                {
                    ++skipped;
                    log::Info("用户取消导入 HTML 所在文件夹：{}",
                              WideToUtf8(parentDir.wstring()));
                    continue;
                }
            }
        }

        log::Info("开始导入壁纸文件：{}（类型：{}）", WideToUtf8(file.wstring()),
                  WideToUtf8(kind));
        std::wstring id;
        std::string error;
        if (!store_.ImportSingleFile(extraLibraries_, file, id, error))
        {
            log::Warn("导入壁纸文件失败：{}：{}", WideToUtf8(file.wstring()), error);
            failures.push_back(WideToUtf8(file.filename().wstring()) + "：" + error);
            continue;
        }
        successIds.push_back(id);
    }

    if (successIds.empty())
    {
        if (!failures.empty())
        {
            SendToast("导入失败：" + failures.front(), "error");
        }
        else if (skipped > 0)
        {
            SendToast("已取消导入");
        }
        return;
    }

    ScheduleSave();
    RebuildThumbnailPlan();
    AddPreviewHostMappings();
    SendState();
    UpdateTrayTooltip();

    if (successIds.size() == 1)
    {
        // 单个文件导入后直接作为当前壁纸（Lively 行为）
        ApplyWallpaper(successIds.front());
        if (!failures.empty())
        {
            SendToast("部分文件未能导入：" + failures.front(), "error");
        }
    }
    else
    {
        SendToast("已导入 " + std::to_string(successIds.size()) + " 张壁纸");
        if (!failures.empty())
        {
            SendToast("部分文件未能导入：" + failures.front(), "error");
        }
    }
}

void UiApp::ImportWallpaperFolderDialog()
{
    const std::filesystem::path source =
        BrowseForFolder(L"选择壁纸包文件夹（根目录需包含 wallpaper.json）");
    if (source.empty())
    {
        return;
    }
    log::Info("开始导入壁纸包：{}", WideToUtf8(source.wstring()));
    std::wstring id;
    std::string error;
    if (!store_.ImportLibraryDir(extraLibraries_, source, id, error))
    {
        log::Warn("导入壁纸包失败：{}", error);
        SendToast("导入失败：" + error, "error");
        return;
    }
    ScheduleSave();
    RebuildThumbnailPlan();
    AddPreviewHostMappings();
    SendState();
    UpdateTrayTooltip();
    const LibraryItem* item = store_.Find(id);
    SendToast("已导入壁纸：" +
              WideToUtf8(item ? item->pkg.title : std::wstring_view(id)));
}

void UiApp::ChangeLibraryDirDialog()
{
    const std::filesystem::path oldDir = paths_.userWallpapers;
    const std::filesystem::path newDir = BrowseForFolder(L"选择壁纸包存储位置");
    if (newDir.empty())
    {
        return;
    }

    std::filesystem::path target = newDir;
    {
        std::error_code ec;
        const std::filesystem::path canonical = std::filesystem::weakly_canonical(target, ec);
        if (!ec)
        {
            target = canonical;
        }
    }
    if (CanonicalLowerPath(oldDir) == CanonicalLowerPath(target))
    {
        SendToast("壁纸包存储位置未改变");
        return;
    }
    if (IsSameOrInsidePath(target, paths_.builtinWallpapers) ||
        IsSameOrInsidePath(target, paths_.uiDir) || IsSameOrInsidePath(target, oldDir) ||
        IsSameOrInsidePath(oldDir, target))
    {
        SendToast("不能选择该目录：请选择与当前壁纸库及内置资源目录互不包含的位置", "error");
        return;
    }

    bool oldHasItems = false;
    {
        std::error_code ec;
        for (std::filesystem::directory_iterator it(oldDir, ec), end;
             !ec && it != end; it.increment(ec))
        {
            oldHasItems = true;
            break;
        }
    }

    bool migrate = false;
    if (oldHasItems)
    {
        const std::wstring text =
            L"壁纸包存储位置将从：\n" + oldDir.wstring() + L"\n更改为：\n" + target.wstring() +
            L"\n\n是否将现有壁纸迁移到新位置？\n\n"
            L"是：迁移现有壁纸后切换\n"
            L"否：仅切换位置（旧文件保留在原处）\n"
            L"取消：不更改";
        const int choice = MessageBoxW(hwnd_, text.c_str(), L"更改壁纸包存储位置",
                                       MB_YESNOCANCEL | MB_ICONQUESTION);
        if (choice == IDCANCEL)
        {
            return;
        }
        migrate = (choice == IDYES);
    }

    const std::wstring oldApplied = store_.appliedId();
    bool appliedWasUser = false;
    if (const LibraryItem* item = store_.Find(oldApplied))
    {
        appliedWasUser = item->userLibrary;
    }

    std::string error;
    if (!store_.SetWallpaperDir(target, migrate, error))
    {
        log::Warn("更改壁纸包存储位置失败：{}", error);
        SendToast("更改壁纸包存储位置失败：" + error, "error");
        return;
    }
    paths_ = store_.Paths();
    if (!store_.SaveSettings())
    {
        log::Warn("保存壁纸库位置设置失败");
    }
    store_.ScanLibraries(extraLibraries_);
    RebuildThumbnailPlan();
    AddPreviewHostMappings();
    SendState();
    UpdateTrayTooltip();

    const std::wstring newApplied = store_.appliedId();
    if ((newApplied != oldApplied || (appliedWasUser && migrate)) && !newApplied.empty())
    {
        ApplyWallpaper(newApplied);
    }
    log::Info("壁纸包存储位置已更改：{} → {}（迁移现有壁纸={}）",
              WideToUtf8(oldDir.wstring()), WideToUtf8(target.wstring()),
              migrate ? "是" : "否");
    SendToast("壁纸包存储位置已更改：" + WideToUtf8(target.wstring()));
}

void UiApp::PickPropertyFile(const std::wstring& wallpaperId, const std::string& key)
{
    LibraryItem* item = store_.Find(wallpaperId);
    if (!item)
    {
        return;
    }
    const std::filesystem::path file = BrowseForFile(L"选择属性文件", L"所有文件", L"*.*");
    if (file.empty())
    {
        return;
    }
    const std::string pathUtf8 = WideToUtf8(file.wstring());
    if (store_.SetPropertyValue(*item, key, lwp::json::Value::MakeString(pathUtf8)))
    {
        ScheduleSave();
        lwp::json::Value cmd = lwp::json::Value::MakeObject({});
        cmd.Set("type", lwp::json::Value::MakeString("setProperty"));
        cmd.Set("wallpaperId", lwp::json::Value::MakeString(WideToUtf8(wallpaperId)));
        cmd.Set("key", lwp::json::Value::MakeString(key));
        cmd.Set("value", lwp::json::Value::MakeString(pathUtf8));
        SendCoreCommand(cmd);
        lwp::json::Value msg = lwp::json::Value::MakeObject({});
        msg.Set("type", lwp::json::Value::MakeString("values"));
        msg.Set("wallpaperId", lwp::json::Value::MakeString(WideToUtf8(wallpaperId)));
        msg.Set("values", store_.ValuesFor(*item));
        SendToUi(msg);
        log::Info("属性文件已选择：{}.{} = {}", WideToUtf8(wallpaperId), key, pathUtf8);
    }
}

std::filesystem::path UiApp::BrowseForFolder(const wchar_t* title)
{
    Microsoft::WRL::ComPtr<IFileOpenDialog> dialog;
    const HRESULT hr = CoCreateInstance(CLSID_FileOpenDialog, nullptr, CLSCTX_INPROC_SERVER,
                                        IID_PPV_ARGS(&dialog));
    if (FAILED(hr) || !dialog)
    {
        log::Warn("创建文件夹选择对话框失败：hr=0x{:08X}", static_cast<unsigned>(hr));
        return {};
    }
    DWORD options = 0;
    dialog->GetOptions(&options);
    dialog->SetOptions(options | FOS_PICKFOLDERS | FOS_FORCEFILESYSTEM | FOS_PATHMUSTEXIST |
                       FOS_NOCHANGEDIR);
    dialog->SetTitle(title);
    if (FAILED(dialog->Show(hwnd_)))
    {
        return {};
    }
    Microsoft::WRL::ComPtr<IShellItem> item;
    if (FAILED(dialog->GetResult(&item)) || !item)
    {
        return {};
    }
    PWSTR path = nullptr;
    if (FAILED(item->GetDisplayName(SIGDN_FILESYSPATH, &path)) || !path)
    {
        return {};
    }
    std::filesystem::path result(path);
    CoTaskMemFree(path);
    return result;
}

std::filesystem::path UiApp::BrowseForFile(const wchar_t* title, const wchar_t* filterName,
                                           const wchar_t* filterSpec)
{
    Microsoft::WRL::ComPtr<IFileOpenDialog> dialog;
    const HRESULT hr = CoCreateInstance(CLSID_FileOpenDialog, nullptr, CLSCTX_INPROC_SERVER,
                                        IID_PPV_ARGS(&dialog));
    if (FAILED(hr) || !dialog)
    {
        log::Warn("创建文件选择对话框失败：hr=0x{:08X}", static_cast<unsigned>(hr));
        return {};
    }
    DWORD options = 0;
    dialog->GetOptions(&options);
    dialog->SetOptions(options | FOS_FORCEFILESYSTEM | FOS_PATHMUSTEXIST | FOS_NOCHANGEDIR |
                       FOS_FILEMUSTEXIST);
    dialog->SetTitle(title);
    const COMDLG_FILTERSPEC filter{filterName, filterSpec};
    dialog->SetFileTypes(1, &filter);
    dialog->SetFileTypeIndex(1);
    if (FAILED(dialog->Show(hwnd_)))
    {
        return {};
    }
    Microsoft::WRL::ComPtr<IShellItem> item;
    if (FAILED(dialog->GetResult(&item)) || !item)
    {
        return {};
    }
    PWSTR path = nullptr;
    if (FAILED(item->GetDisplayName(SIGDN_FILESYSPATH, &path)) || !path)
    {
        return {};
    }
    std::filesystem::path result(path);
    CoTaskMemFree(path);
    return result;
}

std::vector<std::filesystem::path> UiApp::BrowseForWallpaperFiles(const wchar_t* title)
{
    std::vector<std::filesystem::path> results;
    Microsoft::WRL::ComPtr<IFileOpenDialog> dialog;
    const HRESULT hr = CoCreateInstance(CLSID_FileOpenDialog, nullptr, CLSCTX_INPROC_SERVER,
                                        IID_PPV_ARGS(&dialog));
    if (FAILED(hr) || !dialog)
    {
        log::Warn("创建文件选择对话框失败：hr=0x{:08X}", static_cast<unsigned>(hr));
        return results;
    }
    DWORD options = 0;
    dialog->GetOptions(&options);
    dialog->SetOptions(options | FOS_FORCEFILESYSTEM | FOS_PATHMUSTEXIST | FOS_NOCHANGEDIR |
                       FOS_FILEMUSTEXIST | FOS_ALLOWMULTISELECT);
    dialog->SetTitle(title);

    static const COMDLG_FILTERSPEC filters[] = {
        {L"所有支持的壁纸文件",
         L"*.jpg;*.jpeg;*.png;*.bmp;*.tif;*.tiff;*.gif;*.mp4;*.webm;*.mkv;*.mov;*.m4v;"
         L"*.avi;*.html;*.htm"},
        {L"图片与动图", L"*.jpg;*.jpeg;*.png;*.bmp;*.tif;*.tiff;*.gif"},
        {L"视频", L"*.mp4;*.webm;*.mkv;*.mov;*.m4v;*.avi"},
        {L"网页", L"*.html;*.htm"},
        {L"所有文件", L"*.*"},
    };
    dialog->SetFileTypes(static_cast<UINT>(sizeof(filters) / sizeof(filters[0])), filters);
    dialog->SetFileTypeIndex(1);

    if (FAILED(dialog->Show(hwnd_)))
    {
        return results;
    }
    Microsoft::WRL::ComPtr<IShellItemArray> items;
    if (FAILED(dialog->GetResults(&items)) || !items)
    {
        return results;
    }
    DWORD count = 0;
    items->GetCount(&count);
    for (DWORD i = 0; i < count; ++i)
    {
        Microsoft::WRL::ComPtr<IShellItem> item;
        if (FAILED(items->GetItemAt(i, &item)) || !item)
        {
            continue;
        }
        PWSTR path = nullptr;
        if (FAILED(item->GetDisplayName(SIGDN_FILESYSPATH, &path)) || !path)
        {
            continue;
        }
        results.emplace_back(path);
        CoTaskMemFree(path);
    }
    return results;
}

// ============================================================================
//  托盘 / 热键
// ============================================================================

void UiApp::AddTrayIcon()
{
    if (trayAdded_ || !hwnd_)
    {
        return;
    }
    NOTIFYICONDATAW nid{};
    nid.cbSize = sizeof(nid);
    nid.hWnd = hwnd_;
    nid.uID = 1;
    nid.uFlags = NIF_MESSAGE | NIF_ICON | NIF_TIP | NIF_SHOWTIP;
    nid.uCallbackMessage = kMsgTrayIcon;
    nid.hIcon = iconSmall_ ? iconSmall_ : icon_;
    const std::wstring tip = TooltipText(store_);
    wcsncpy_s(nid.szTip, tip.c_str(), _TRUNCATE);
    if (!Shell_NotifyIconW(NIM_ADD, &nid))
    {
        log::Warn("添加托盘图标失败：GetLastError={}", GetLastError());
        return;
    }
    NOTIFYICONDATAW version{};
    version.cbSize = sizeof(version);
    version.hWnd = hwnd_;
    version.uID = 1;
    version.uFlags = NIF_MESSAGE;
    version.uCallbackMessage = kMsgTrayIcon;
    version.uVersion = NOTIFYICON_VERSION_4;
    Shell_NotifyIconW(NIM_SETVERSION, &version);
    trayAdded_ = true;
    log::Info("托盘图标已添加");
}

void UiApp::RemoveTrayIcon()
{
    if (!trayAdded_ || !hwnd_)
    {
        trayAdded_ = false;
        return;
    }
    NOTIFYICONDATAW nid{};
    nid.cbSize = sizeof(nid);
    nid.hWnd = hwnd_;
    nid.uID = 1;
    Shell_NotifyIconW(NIM_DELETE, &nid);
    trayAdded_ = false;
}

void UiApp::UpdateTrayTooltip()
{
    if (!trayAdded_ || !hwnd_)
    {
        return;
    }
    NOTIFYICONDATAW nid{};
    nid.cbSize = sizeof(nid);
    nid.hWnd = hwnd_;
    nid.uID = 1;
    nid.uFlags = NIF_TIP | NIF_SHOWTIP;
    const std::wstring tip = TooltipText(store_);
    wcsncpy_s(nid.szTip, tip.c_str(), _TRUNCATE);
    Shell_NotifyIconW(NIM_MODIFY, &nid);
}

void UiApp::ShowTrayMenu()
{
    if (!hwnd_)
    {
        return;
    }
    HMENU menu = CreatePopupMenu();
    if (!menu)
    {
        return;
    }

    const bool visible = IsWindowVisible(hwnd_) && !IsIconic(hwnd_);
    AppendMenuW(menu, MF_STRING, kCmdShowToggle,
                visible ? L"隐藏主界面" : L"打开主界面");
    AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);

    std::wstring pauseLabel = store_.paused() ? L"继续壁纸" : L"暂停壁纸";
    if (hotkeyPause_)
    {
        pauseLabel += L"\tCtrl+Alt+P";
    }
    AppendMenuW(menu, MF_STRING | (store_.paused() ? MF_CHECKED : MF_UNCHECKED),
                kCmdTogglePause, pauseLabel.c_str());

    std::wstring muteLabel = L"静音";
    if (hotkeyMute_)
    {
        muteLabel += L"\tCtrl+Alt+M";
    }
    AppendMenuW(menu, MF_STRING | (store_.muted() ? MF_CHECKED : MF_UNCHECKED),
                kCmdToggleMute, muteLabel.c_str());

    // 音量子菜单：当前音量 + 0/20/40/60/80/100% 快捷档位
    HMENU volumeMenu = CreatePopupMenu();
    const std::wstring currentVol = std::format(L"当前音量：{}%", store_.volume());
    AppendMenuW(volumeMenu, MF_STRING | MF_DISABLED | MF_GRAYED, 0, currentVol.c_str());
    AppendMenuW(volumeMenu, MF_SEPARATOR, 0, nullptr);
    for (int i = 0; i < 6; ++i)
    {
        const int pct = kVolumeSteps[i];
        const std::wstring label = std::format(L"{}%", pct);
        UINT flags = MF_STRING;
        if (store_.volume() == pct)
        {
            flags |= MF_CHECKED;
        }
        AppendMenuW(volumeMenu, flags, kCmdVolumeBase + static_cast<UINT>(i), label.c_str());
    }
    AppendMenuW(menu, MF_POPUP, reinterpret_cast<UINT_PTR>(volumeMenu), L"音量");

    // 切换壁纸子菜单（按壁纸库顺序；最多 40 项避免命令 ID 冲突）
    HMENU wallMenu = CreatePopupMenu();
    const auto& items = store_.Items();
    for (std::size_t i = 0; i < items.size() && i < 40; ++i)
    {
        const std::wstring label = EscapeMenuLabel(items[i].pkg.title);
        UINT flags = MF_STRING;
        if (items[i].pkg.id == store_.appliedId())
        {
            flags |= MF_CHECKED;
        }
        AppendMenuW(wallMenu, flags, kCmdWallpaperBase + static_cast<UINT>(i), label.c_str());
    }
    if (items.empty())
    {
        AppendMenuW(wallMenu, MF_STRING | MF_DISABLED | MF_GRAYED, 0, L"（壁纸库为空）");
    }
    AppendMenuW(menu, MF_POPUP, reinterpret_cast<UINT_PTR>(wallMenu), L"切换壁纸");

    AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(menu, MF_STRING, kCmdSettings, L"设置...");
    AppendMenuW(menu, MF_STRING, kCmdExit, L"退出");

    POINT pt{};
    GetCursorPos(&pt);
    SetForegroundWindow(hwnd_);
    const UINT cmd = TrackPopupMenuEx(menu, TPM_RIGHTBUTTON | TPM_RETURNCMD | TPM_NONOTIFY, pt.x,
                                      pt.y, hwnd_, nullptr);
    PostMessageW(hwnd_, WM_NULL, 0, 0);
    DestroyMenu(menu);
    if (cmd != 0)
    {
        HandleTrayCommand(cmd);
    }
}

void UiApp::HandleTrayCommand(UINT cmd)
{
    if (cmd == kCmdShowToggle)
    {
        ToggleWindowVisibility();
    }
    else if (cmd == kCmdTogglePause)
    {
        TogglePause();
    }
    else if (cmd == kCmdToggleMute)
    {
        ToggleMute();
    }
    else if (cmd >= kCmdVolumeBase && cmd < kCmdVolumeBase + 6)
    {
        const std::size_t index = cmd - kCmdVolumeBase;
        SetVolumeState(kVolumeSteps[index]);
    }
    else if (cmd >= kCmdWallpaperBase && cmd < kCmdWallpaperBase + 40)
    {
        const std::size_t index = cmd - kCmdWallpaperBase;
        const auto& items = store_.Items();
        if (index < items.size())
        {
            ApplyWallpaper(items[index].pkg.id);
        }
    }
    else if (cmd == kCmdSettings)
    {
        ShowMainWindow();
        SendToUiRaw("{\"type\":\"openSettings\"}");
    }
    else if (cmd == kCmdExit)
    {
        log::Info("托盘菜单：退出程序");
        ExitApp();
    }
}

void UiApp::RegisterGlobalHotkeys()
{
    if (!hwnd_)
    {
        return;
    }
    hotkeyPause_ = RegisterHotKey(hwnd_, 1, MOD_CONTROL | MOD_ALT | MOD_NOREPEAT, 'P') != FALSE;
    if (!hotkeyPause_)
    {
        log::Warn("注册全局热键 Ctrl+Alt+P 失败：GetLastError={}", GetLastError());
    }
    hotkeyMute_ = RegisterHotKey(hwnd_, 2, MOD_CONTROL | MOD_ALT | MOD_NOREPEAT, 'M') != FALSE;
    if (!hotkeyMute_)
    {
        log::Warn("注册全局热键 Ctrl+Alt+M 失败：GetLastError={}", GetLastError());
    }
    log::Info("全局热键：暂停/继续 Ctrl+Alt+P={}，静音 Ctrl+Alt+M={}",
              hotkeyPause_ ? "成功" : "未注册", hotkeyMute_ ? "成功" : "未注册");
}

// ============================================================================
//  核心壁纸服务（LivaPaperCore.exe）集成
// ============================================================================

std::filesystem::path UiApp::CoreExePath() const
{
    wchar_t buf[MAX_PATH];
    const DWORD n = GetEnvironmentVariableW(L"LWP_CORE_EXE", buf, MAX_PATH);
    if (n > 0 && n < MAX_PATH)
    {
        return std::filesystem::path(buf);
    }
    return paths_.exeDir / L"LivaPaperCore.exe";
}

void UiApp::SendCoreCommand(const lwp::json::Value& message)
{
    const std::string line = lwp::json::Serialize(message);
    if (!coreClient_.Send(line))
    {
        log::Warn("向核心服务发送命令失败（核心可能未运行）：{}", line.substr(0, 140));
    }
}

void UiApp::StartCore()
{
    if (coreShutdown_ || exiting_)
    {
        return;
    }
    if (coreRetryTimer_ && hwnd_)
    {
        KillTimer(hwnd_, kTimerCoreRetry);
        coreRetryTimer_ = 0;
    }
    const std::filesystem::path exe = CoreExePath();
    std::wstring wallpaperArg;
    if (const LibraryItem* current = store_.Current())
    {
        wallpaperArg = current->pkg.root.wstring();
    }
    std::string error;
    if (!coreClient_.Start(exe, wallpaperArg, error))
    {
        log::Error("启动核心壁纸服务失败：{}", error);
        SendToast("无法启动壁纸引擎：" + error, "error");
        ScheduleCoreRestart();
        return;
    }
    coreRetryDelayMs_ = 600;
    SendInitialCoreState();
}

void UiApp::SendInitialCoreState()
{
    using lwp::json::Value;
    // 先下发帧率上限，核心创建/重建播放器时即可按正确档位启动（0=不限）
    Value fps = Value::MakeObject({});
    fps.Set("type", Value::MakeString("setFpsLimit"));
    fps.Set("fps", Value::MakeNumber(store_.fpsLimit()));
    SendCoreCommand(fps);
    if (const LibraryItem* item = store_.Current())
    {
        Value cmd = Value::MakeObject({});
        cmd.Set("type", Value::MakeString("applyWallpaper"));
        cmd.Set("id", Value::MakeString(WideToUtf8(item->pkg.id)));
        cmd.Set("packageRoot", Value::MakeString(WideToUtf8(item->pkg.root.wstring())));
        cmd.Set("values", store_.ValuesFor(*item));
        cmd.Set("volume", Value::MakeNumber(store_.volume()));
        cmd.Set("muted", Value::MakeBool(store_.muted()));
        cmd.Set("userPaused", Value::MakeBool(store_.paused()));
        SendCoreCommand(cmd);
    }
    else
    {
        Value volume = Value::MakeObject({});
        volume.Set("type", Value::MakeString("setVolume"));
        volume.Set("volume", Value::MakeNumber(store_.volume()));
        SendCoreCommand(volume);
        Value muted = Value::MakeObject({});
        muted.Set("type", Value::MakeString("setMuted"));
        muted.Set("muted", Value::MakeBool(store_.muted()));
        SendCoreCommand(muted);
        Value paused = Value::MakeObject({});
        paused.Set("type", Value::MakeString("setPaused"));
        paused.Set("paused", Value::MakeBool(store_.paused()));
        SendCoreCommand(paused);
    }
}

void UiApp::OnCoreEvent(const std::string& line)
{
    lwp::json::Value ev;
    lwp::json::ParseError perr;
    if (!lwp::json::Parse(line, ev, &perr) || !ev.IsObject())
    {
        log::Warn("核心服务输出非 JSON 行（忽略）：{}", line.substr(0, 200));
        return;
    }
    const std::string* type = StringField(ev, "type");
    if (!type)
    {
        return;
    }
    if (*type == "status")
    {
        ApplyCoreStatus(ev);
        return;
    }
    if (*type == "error")
    {
        const std::string* msg = StringField(ev, "message");
        const std::string* context = StringField(ev, "context");
        const std::string text = msg ? *msg : std::string("未知错误");
        log::Warn("核心服务错误（{}）：{}", context ? *context : "unknown", text);
        SendToast("壁纸引擎：" + text, "error");
        return;
    }
    log::Warn("未知的核心服务事件类型：{}", *type);
}

void UiApp::ApplyCoreStatus(const lwp::json::Value& status)
{
    bool changed = false;
    const std::string* appliedField = StringField(status, "appliedId");
    coreAppliedId_ = appliedField ? *appliedField : std::string();
    // 正在等待物理删除的壁纸可能仍被核心短暂上报（切换/停止播放器需要一点时间），
    // 不要让旧 appliedId 把 UI 刚切换/清除的状态改回去
    bool pendingDeleteReported = false;
    for (const PendingDelete& pending : pendingDeletes_)
    {
        if (coreAppliedId_ == WideToUtf8(pending.id))
        {
            pendingDeleteReported = true;
            break;
        }
    }
    if (!coreAppliedId_.empty() && !pendingDeleteReported)
    {
        const std::wstring idWide = Utf8ToWide(coreAppliedId_);
        if (store_.Find(idWide) && store_.appliedId() != idWide)
        {
            log::Info("核心服务确认当前壁纸：{}", coreAppliedId_);
            store_.ApplyWallpaper(idWide);
            changed = true;
        }
    }
    if (const lwp::json::Value* v = Field(status, "userPaused"); v && v->IsBool())
    {
        if (store_.paused() != v->BoolValue())
        {
            store_.SetPaused(v->BoolValue());
            changed = true;
        }
    }
    if (const lwp::json::Value* v = Field(status, "volume"); v && v->IsNumber())
    {
        const int vol = std::clamp(static_cast<int>(std::lround(v->NumberValue())), 0, 100);
        if (store_.volume() != vol)
        {
            store_.SetVolume(vol);
            changed = true;
        }
    }
    if (const lwp::json::Value* v = Field(status, "muted"); v && v->IsBool())
    {
        if (store_.muted() != v->BoolValue())
        {
            store_.SetMuted(v->BoolValue());
            changed = true;
        }
    }
    if (const lwp::json::Value* v = Field(status, "paused"); v && v->IsBool())
    {
        coreAggregatePaused_ = v->BoolValue();
    }
    coreReasons_.clear();
    if (const lwp::json::Value* reasons = Field(status, "reasons");
        reasons && reasons->IsArray())
    {
        for (const auto& r : reasons->ArrayValue())
        {
            if (r.IsString())
            {
                coreReasons_.push_back(r.StringValue());
            }
        }
    }
    hasCoreStatus_ = true;
    if (changed)
    {
        ScheduleSave();
    }
    ProcessPendingDeletes();  // 核心已切换到目标壁纸/清除旧壁纸时立即物理删除待删目录
    BroadcastCurrent();
}

void UiApp::OnCoreExited()
{
    hasCoreStatus_ = false;
    coreAppliedId_.clear();
    if (exiting_ || coreShutdown_)
    {
        return;
    }
    log::Warn("核心壁纸服务意外退出，{} ms 后自动重启", coreRetryDelayMs_);
    ScheduleCoreRestart();
}

void UiApp::ScheduleCoreRestart()
{
    if (exiting_ || coreShutdown_ || !hwnd_)
    {
        return;
    }
    if (coreRetryTimer_)
    {
        KillTimer(hwnd_, kTimerCoreRetry);
    }
    const UINT delay = static_cast<UINT>(std::max(300, coreRetryDelayMs_));
    coreRetryTimer_ = SetTimer(hwnd_, kTimerCoreRetry, delay, nullptr);
    coreRetryDelayMs_ = std::min(5000, coreRetryDelayMs_ * 2);
}

void UiApp::HandleSetAutostart(bool enabled)
{
    const std::filesystem::path exe = paths_.exeDir / L"LivaPaper.exe";
    std::string error;
    if (!SetAutoStartEnabled(enabled, exe, error))
    {
        log::Warn("设置开机自启动失败：{}", error);
        SendToast("设置开机自启动失败：" + error, "error");
        SendState();  // 让界面开关恢复为注册表真实状态
        return;
    }
    autostartEnabled_ = enabled;
    SendState();
    SendToast(enabled ? "已开启开机自启动" : "已关闭开机自启动");
}

// ============================================================================
//  实时预览（右侧预览壁纸 + 底部当前壁纸）
// ============================================================================

std::wstring UiApp::PreviewHostFor(const std::wstring& id) const
{
    const std::string hex = std::format("{:016x}", Fnv1a64(WideToUtf8(id)));
    return L"pkg-" + Utf8ToWide(hex) + L".livapaper.local";
}

void UiApp::InjectPreviewBridgeScript()
{
    if (!webview_)
    {
        return;
    }
    const HRESULT hr = webview_->AddScriptToExecuteOnDocumentCreated(
        kPreviewBridgeScript,
        Microsoft::WRL::Callback<ICoreWebView2AddScriptToExecuteOnDocumentCreatedCompletedHandler>(
            [](HRESULT result, LPCWSTR) -> HRESULT {
                if (FAILED(result))
                {
                    log::Warn("注入预览桥接脚本失败：hr=0x{:08X}", static_cast<unsigned>(result));
                }
                return S_OK;
            })
            .Get());
    if (FAILED(hr))
    {
        log::Warn("注册预览桥接脚本失败：hr=0x{:08X}", static_cast<unsigned>(hr));
    }
}

void UiApp::AddPreviewHostMappings()
{
    if (!webview_)
    {
        return;
    }
    Microsoft::WRL::ComPtr<ICoreWebView2_3> webview3;
    if (FAILED(webview_.As(&webview3)) || !webview3)
    {
        return;
    }
    for (const LibraryItem& item : store_.Items())
    {
        if (item.pkg.root.empty())
        {
            continue;
        }
        const std::wstring host = PreviewHostFor(item.pkg.id);
        const std::wstring& root = item.pkg.root.wstring();
        const auto mapped = mappedPreviewRoots_.find(host);
        if (mapped != mappedPreviewRoots_.end() && mapped->second == root)
        {
            continue;  // 已映射到同一目录
        }
        const HRESULT hr = webview3->SetVirtualHostNameToFolderMapping(
            host.c_str(), root.c_str(),
            COREWEBVIEW2_HOST_RESOURCE_ACCESS_KIND_DENY_CORS);
        if (FAILED(hr))
        {
            log::Warn("映射预览虚拟主机失败：id={} host={} hr=0x{:08X}",
                      WideToUtf8(item.pkg.id), WideToUtf8(host), static_cast<unsigned>(hr));
            continue;
        }
        mappedPreviewRoots_[host] = root;  // 壁纸库迁移后同一主机名会重新映射到新目录
    }
}

std::string UiApp::BuildPreviewUrl(const LibraryItem& item) const
{
    const std::wstring host = PreviewHostFor(item.pkg.id);
    const std::wstring entryUrl = L"https://" + host + L"/" + EncodeUrlPath(item.pkg.entry);
    if (item.pkg.type == L"video")
    {
        return WideToUtf8(L"https://livapaper.local/video-preview.html?src=" +
                          EncodeUrlComponent(entryUrl));
    }
    return WideToUtf8(entryUrl);
}

}  // namespace mslwp::ui
