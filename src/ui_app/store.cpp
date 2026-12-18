// ============================================================================
//  ui_app/store 实现
// ============================================================================

#include "ui_app/store.h"

#include "common/log.h"
#include "common/text.h"

#include <windows.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cwctype>
#include <format>
#include <fstream>
#include <system_error>
#include <utility>

namespace mslwp::ui {

namespace log = lwp::log;

namespace {

constexpr std::streamoff kMaxSettingsBytes = 4 * 1024 * 1024;

std::filesystem::path ExecutableDir()
{
    std::wstring buf(MAX_PATH, L'\0');
    for (;;)
    {
        const DWORD n = GetModuleFileNameW(nullptr, buf.data(), static_cast<DWORD>(buf.size()));
        if (n == 0)
        {
            return std::filesystem::current_path();
        }
        if (n < buf.size())
        {
            buf.resize(n);
            break;
        }
        buf.resize(buf.size() * 2);
    }
    return std::filesystem::path(buf).parent_path();
}

std::filesystem::path KnownFolder(const wchar_t* envName)
{
    wchar_t buf[MAX_PATH];
    const DWORD n = GetEnvironmentVariableW(envName, buf, MAX_PATH);
    if (n > 0 && n < MAX_PATH)
    {
        return std::filesystem::path(buf);
    }
    return {};
}

bool IsHexColor(std::string_view s)
{
    if (s.size() != 7 || s[0] != '#')
    {
        return false;
    }
    for (std::size_t i = 1; i < 7; ++i)
    {
        const char c = s[i];
        const bool hex = (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') ||
                         (c >= 'A' && c <= 'F');
        if (!hex)
        {
            return false;
        }
    }
    return true;
}

std::string ToLowerAscii(std::string s)
{
    for (char& c : s)
    {
        if (c >= 'A' && c <= 'Z')
        {
            c = static_cast<char>(c - 'A' + 'a');
        }
    }
    return s;
}

std::wstring ToLowerWide(std::wstring s)
{
    for (wchar_t& c : s)
    {
        c = static_cast<wchar_t>(std::towlower(c));
    }
    return s;
}

std::wstring LowerExtension(const std::filesystem::path& p)
{
    return ToLowerWide(p.extension().wstring());
}

bool IsVideoExt(const std::wstring& ext)
{
    return ext == L".mp4" || ext == L".webm" || ext == L".mkv" || ext == L".mov" ||
           ext == L".m4v" || ext == L".avi";
}

bool IsStaticImageExt(const std::wstring& ext)
{
    return ext == L".jpg" || ext == L".jpeg" || ext == L".png" || ext == L".bmp" ||
           ext == L".tif" || ext == L".tiff";
}

// 把壁纸 id 变成安全的目录名（保留 Unicode 字母数字、'-'、'_'，其余替换为 '_'）
std::wstring SafeFolderName(std::wstring_view id)
{
    std::wstring out;
    out.reserve(id.size());
    for (wchar_t c : id)
    {
        if (IsCharAlphaNumericW(c) || c == L'-' || c == L'_')
        {
            out.push_back(c);
        }
        else
        {
            out.push_back(L'_');
        }
    }
    if (out.empty())
    {
        out = L"wallpaper";
    }
    if (out.size() > 64)
    {
        out.resize(64);
    }
    return out;
}

bool PathsEqual(const std::filesystem::path& a, const std::filesystem::path& b)
{
    if (a.empty() || b.empty())
    {
        return false;
    }
    std::error_code ecA;
    std::error_code ecB;
    const std::wstring ca = std::filesystem::weakly_canonical(a, ecA).wstring();
    const std::wstring cb = std::filesystem::weakly_canonical(b, ecB).wstring();
    const std::wstring& wa = ecA ? a.wstring() : ca;
    const std::wstring& wb = ecB ? b.wstring() : cb;
    return CompareStringOrdinal(wa.c_str(), -1, wb.c_str(), -1, TRUE) == CSTR_EQUAL;
}

// child 是否等于 parent 或位于 parent 目录之下（大小写不敏感）
bool IsPathSameOrInside(const std::filesystem::path& child, const std::filesystem::path& parent)
{
    if (child.empty() || parent.empty())
    {
        return false;
    }
    std::error_code ecC;
    std::error_code ecP;
    std::wstring c = std::filesystem::weakly_canonical(child, ecC).wstring();
    std::wstring p = std::filesystem::weakly_canonical(parent, ecP).wstring();
    if (ecC)
    {
        c = child.wstring();
    }
    if (ecP)
    {
        p = parent.wstring();
    }
    for (wchar_t& ch : c)
    {
        ch = static_cast<wchar_t>(std::towlower(ch));
        if (ch == L'/')
        {
            ch = L'\\';
        }
    }
    for (wchar_t& ch : p)
    {
        ch = static_cast<wchar_t>(std::towlower(ch));
        if (ch == L'/')
        {
            ch = L'\\';
        }
    }
    if (c == p)
    {
        return true;
    }
    if (!p.empty() && p.back() != L'\\')
    {
        p.push_back(L'\\');
    }
    return c.size() > p.size() && c.compare(0, p.size(), p) == 0;
}

// 递归复制目录内容（跳过符号链接，避免把目录外的东西带进来）；失败写 error
bool CopyDirectoryContents(const std::filesystem::path& sourceDir,
                           const std::filesystem::path& destDir, std::string& error)
{
    std::error_code ec;
    std::filesystem::create_directories(destDir, ec);
    if (ec)
    {
        error = "创建目标目录失败：" + lwp::text::WideToUtf8(destDir.wstring());
        return false;
    }
    std::filesystem::recursive_directory_iterator it(
        sourceDir, std::filesystem::directory_options::skip_permission_denied, ec);
    const std::filesystem::recursive_directory_iterator end;
    for (; !ec && it != end; it.increment(ec))
    {
        const auto& entry = *it;
        std::error_code typeEc;
        if (entry.is_symlink(typeEc))
        {
            continue;
        }
        const auto rel = std::filesystem::relative(entry.path(), sourceDir, ec);
        if (ec)
        {
            break;
        }
        const auto target = destDir / rel;
        if (entry.is_directory(typeEc))
        {
            std::filesystem::create_directories(target, ec);
            if (ec)
            {
                break;
            }
        }
        else if (entry.is_regular_file(typeEc))
        {
            std::filesystem::create_directories(target.parent_path(), ec);
            if (ec)
            {
                break;
            }
            std::filesystem::copy_file(entry.path(), target,
                                       std::filesystem::copy_options::overwrite_existing, ec);
            if (ec)
            {
                break;
            }
        }
    }
    if (ec)
    {
        error = "复制目录失败：" + ec.message() + "（" + lwp::text::WideToUtf8(destDir.wstring()) + "）";
        return false;
    }
    return true;
}

// 移动文件或目录（跨盘时退化为复制后删除）
bool MovePath(const std::filesystem::path& src, const std::filesystem::path& dst,
              std::string& error)
{
    std::error_code ec;
    std::filesystem::rename(src, dst, ec);
    if (!ec)
    {
        return true;
    }
    ec.clear();
    if (std::filesystem::is_directory(src, ec) && !ec)
    {
        if (!CopyDirectoryContents(src, dst, error))
        {
            return false;
        }
        std::filesystem::remove_all(src, ec);
        if (ec)
        {
            error = "删除旧目录失败：" + ec.message();
            return false;
        }
        return true;
    }
    ec.clear();
    std::filesystem::copy_file(src, dst, std::filesystem::copy_options::none, ec);
    if (ec)
    {
        error = "移动文件失败：" + ec.message();
        return false;
    }
    std::filesystem::remove(src, ec);
    if (ec)
    {
        error = "删除旧文件失败：" + ec.message();
        return false;
    }
    return true;
}

// std::filesystem::file_time_type → Unix 毫秒
std::int64_t FileTimeToUnixMs(std::filesystem::file_time_type ft)
{
    using namespace std::chrono;
    const auto sys = time_point_cast<system_clock::duration>(
        ft - std::filesystem::file_time_type::clock::now() + system_clock::now());
    return static_cast<std::int64_t>(
        duration_cast<milliseconds>(sys.time_since_epoch()).count());
}

std::string PathUtf8(const std::filesystem::path& p)
{
    return lwp::text::WideToUtf8(p.wstring());
}

// 旧版本（MSLiveWallpaper）数据目录迁移：仅当新目录不存在时整体复制，
// 保留旧目录作为备份；迁移失败只告警，不阻塞启动。
void MigrateLegacyDirectory(const std::filesystem::path& legacyDir,
                            const std::filesystem::path& targetDir, const char* label)
{
    std::error_code ec;
    if (!std::filesystem::is_directory(legacyDir, ec) ||
        std::filesystem::exists(targetDir, ec))
    {
        return;
    }
    std::filesystem::create_directories(targetDir.parent_path(), ec);
    std::filesystem::copy(legacyDir, targetDir,
                          std::filesystem::copy_options::recursive |
                              std::filesystem::copy_options::skip_existing,
                          ec);
    if (ec)
    {
        log::Warn("迁移旧版本{}失败：{}（{} -> {}）", label, ec.message(),
                  PathUtf8(legacyDir), PathUtf8(targetDir));
    }
    else
    {
        log::Info("已迁移旧版本{}：{} -> {}", label, PathUtf8(legacyDir),
                  PathUtf8(targetDir));
    }
}

}  // namespace

AppPaths AppPaths::Resolve()
{
    AppPaths p;
    p.exeDir = ExecutableDir();
    p.uiDir = p.exeDir / L"assets" / L"ui";
    p.builtinWallpapers = p.exeDir / L"assets" / L"default_wallpapers";

    std::filesystem::path appData = KnownFolder(L"APPDATA");
    if (appData.empty())
    {
        appData = p.exeDir;
    }
    p.appDataDir = appData / L"LivaPaper";
    p.settingsFile = p.appDataDir / L"settings.json";
    // 旧版本（MSLiveWallpaper）设置与用户壁纸库迁移（仅新目录不存在时）
    MigrateLegacyDirectory(appData / L"MSLiveWallpaper", p.appDataDir, "用户数据");

    // 用户导入壁纸库默认位置：
    //   开发布局（<repo>\build\bin\<exe>，存在 <repo>\assets\default_wallpapers）→ <repo>\wallpapers
    //   其他/安装布局 → %APPDATA%\LivaPaper\wallpapers（可在设置中更改）
    std::filesystem::path defaultUserWallpapers;
    {
        std::error_code ec;
        const std::filesystem::path repoRoot = p.exeDir.parent_path().parent_path();
        if (!repoRoot.empty() &&
            std::filesystem::is_directory(repoRoot / L"assets" / L"default_wallpapers", ec))
        {
            defaultUserWallpapers = repoRoot / L"wallpapers";
        }
    }
    if (defaultUserWallpapers.empty())
    {
        defaultUserWallpapers = p.appDataDir / L"wallpapers";
    }
    p.userWallpapers = defaultUserWallpapers;

    std::filesystem::path localAppData = KnownFolder(L"LOCALAPPDATA");
    if (localAppData.empty())
    {
        localAppData = p.exeDir;
    }
    p.localAppDataDir = localAppData / L"LivaPaper";
    p.thumbCacheDir = p.localAppDataDir / L"thumbnails";
    p.webviewDataDir = p.localAppDataDir / L"WebView2";
    // 旧版本缩略图缓存迁移（WebView2 缓存不迁移，首次启动自动重建）
    MigrateLegacyDirectory(localAppData / L"MSLiveWallpaper" / L"thumbnails", p.thumbCacheDir,
                           "缩略图缓存");

    std::error_code ec;
    std::filesystem::create_directories(p.appDataDir, ec);
    std::filesystem::create_directories(p.userWallpapers, ec);
    std::filesystem::create_directories(p.thumbCacheDir, ec);
    std::filesystem::create_directories(p.webviewDataDir, ec);
    return p;
}

Store::Store(AppPaths paths) : paths_(std::move(paths))
{
    valuesDoc_ = lwp::json::Value::MakeObject({});
}

void Store::LoadSettings()
{
    theme_ = "dark";
    appliedId_.clear();
    paused_ = false;
    volume_ = 80;
    muted_ = false;
    valuesDoc_ = lwp::json::Value::MakeObject({});
    customWallpaperDir_.clear();
    customTitles_.clear();
    favorites_.clear();
    fpsLimit_ = 30;
    dirty_ = false;

    std::ifstream file(paths_.settingsFile, std::ios::binary);
    if (!file)
    {
        return;
    }
    file.seekg(0, std::ios::end);
    const std::streamoff size = file.tellg();
    if (size <= 0 || size > kMaxSettingsBytes)
    {
        log::Warn("settings.json 大小异常（{} 字节），使用默认设置", size);
        return;
    }
    file.seekg(0, std::ios::beg);
    std::string body(static_cast<std::size_t>(size), '\0');
    if (!file.read(body.data(), size))
    {
        log::Warn("settings.json 读取失败，使用默认设置");
        return;
    }

    lwp::json::Value root;
    lwp::json::ParseError perr;
    if (!lwp::json::Parse(body, root, &perr) || !root.IsObject())
    {
        log::Warn("settings.json 解析失败（{}），使用默认设置", perr.message);
        return;
    }

    if (const auto* t = root.Find("theme"); t && t->IsString())
    {
        if (t->StringValue() == "light" || t->StringValue() == "dark")
        {
            theme_ = t->StringValue();
        }
    }
    if (const auto* a = root.Find("appliedId"); a && a->IsString())
    {
        appliedId_ = lwp::text::Utf8ToWide(a->StringValue());
    }
    if (const auto* p = root.Find("paused"); p && p->IsBool())
    {
        paused_ = p->BoolValue();
    }
    if (const auto* v = root.Find("volume"); v && v->IsNumber())
    {
        volume_ = std::clamp(static_cast<int>(std::lround(v->NumberValue())), 0, 100);
    }
    if (const auto* m = root.Find("muted"); m && m->IsBool())
    {
        muted_ = m->BoolValue();
    }
    if (const auto* values = root.Find("values"); values && values->IsObject())
    {
        valuesDoc_ = *values;
    }
    if (const auto* fps = root.Find("fpsLimit"); fps && fps->IsNumber())
    {
        const int limit = static_cast<int>(std::lround(fps->NumberValue()));
        if (limit == 0 || (limit >= 5 && limit <= 240))
        {
            fpsLimit_ = limit;
        }
        else
        {
            log::Warn("settings.json 中 fpsLimit 非法（{:g}），使用默认 30", fps->NumberValue());
        }
    }
    if (const auto* titles = root.Find("titles"); titles && titles->IsObject())
    {
        for (const auto& [key, value] : titles->ObjectValue())
        {
            if (!value.IsString() || value.StringValue().empty())
            {
                continue;
            }
            customTitles_[lwp::text::Utf8ToWide(key)] = lwp::text::Utf8ToWide(value.StringValue());
        }
        if (!customTitles_.empty())
        {
            log::Info("壁纸名称覆盖已加载：{} 项", customTitles_.size());
        }
    }
    if (const auto* favorites = root.Find("favorites"); favorites && favorites->IsArray())
    {
        for (const auto& item : favorites->ArrayValue())
        {
            if (item.IsString() && !item.StringValue().empty())
            {
                favorites_.insert(lwp::text::Utf8ToWide(item.StringValue()));
            }
        }
        if (!favorites_.empty())
        {
            log::Info("收藏壁纸已加载：{} 项", favorites_.size());
        }
    }
    if (const auto* dir = root.Find("wallpaperDir");
        dir && dir->IsString() && !dir->StringValue().empty())
    {
        std::filesystem::path candidate = lwp::text::Utf8ToWide(dir->StringValue());
        if (candidate.is_relative())
        {
            candidate = paths_.exeDir / candidate;
        }
        std::error_code ec;
        std::filesystem::path canonical = std::filesystem::weakly_canonical(candidate, ec);
        if (!ec)
        {
            candidate = canonical;
        }
        ec.clear();
        std::filesystem::create_directories(candidate, ec);
        if (!ec && std::filesystem::is_directory(candidate, ec))
        {
            paths_.userWallpapers = candidate;
            customWallpaperDir_ = candidate.wstring();
            log::Info("壁纸库位置（settings.json 自定义）：{}", PathUtf8(candidate));
        }
        else
        {
            log::Warn("settings.json 配置的壁纸库位置不可用，回退默认位置：{}（{}）",
                      dir->StringValue(), ec.message());
        }
    }
}

bool Store::SaveSettings()
{
    lwp::json::Value root = lwp::json::Value::MakeObject({});
    root.Set("version", lwp::json::Value::MakeNumber(1));
    root.Set("theme", lwp::json::Value::MakeString(theme_));
    root.Set("appliedId", lwp::json::Value::MakeString(lwp::text::WideToUtf8(appliedId_)));
    root.Set("paused", lwp::json::Value::MakeBool(paused_));
    root.Set("volume", lwp::json::Value::MakeNumber(volume_));
    root.Set("muted", lwp::json::Value::MakeBool(muted_));
    root.Set("values", valuesDoc_.IsObject() ? valuesDoc_ : lwp::json::Value::MakeObject({}));
    root.Set("fpsLimit", lwp::json::Value::MakeNumber(fpsLimit_));
    if (!customTitles_.empty())
    {
        lwp::json::Value titles = lwp::json::Value::MakeObject({});
        for (const auto& [id, title] : customTitles_)
        {
            if (!title.empty())
            {
                titles.Set(lwp::text::WideToUtf8(id), lwp::json::Value::MakeString(lwp::text::WideToUtf8(title)));
            }
        }
        root.Set("titles", std::move(titles));
    }
    if (!favorites_.empty())
    {
        lwp::json::Value favorites = lwp::json::Value::MakeArray({});
        for (const std::wstring& id : favorites_)
        {
            favorites.Push(lwp::json::Value::MakeString(lwp::text::WideToUtf8(id)));
        }
        root.Set("favorites", std::move(favorites));
    }
    if (!customWallpaperDir_.empty())
    {
        root.Set("wallpaperDir",
                 lwp::json::Value::MakeString(lwp::text::WideToUtf8(customWallpaperDir_)));
    }
    const std::string body = lwp::json::Serialize(root);

    std::error_code ec;
    std::filesystem::create_directories(paths_.appDataDir, ec);

    // 原子写：先写临时文件，再替换正式文件，避免写一半时进程退出留下损坏的 JSON
    std::filesystem::path tmp = paths_.settingsFile;
    tmp += L".tmp";
    {
        std::ofstream out(tmp, std::ios::binary | std::ios::trunc);
        if (!out)
        {
            log::Warn("写入设置临时文件失败：{}", PathUtf8(tmp));
            return false;
        }
        out.write(body.data(), static_cast<std::streamsize>(body.size()));
        if (!out.good())
        {
            log::Warn("写入设置临时文件失败（写入不完整）：{}", PathUtf8(tmp));
            return false;
        }
    }
    if (!MoveFileExW(tmp.c_str(), paths_.settingsFile.c_str(),
                     MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH))
    {
        const DWORD err = GetLastError();
        // 少数情况下临时文件被占用/杀毒软件拦截：尝试直接覆盖写正式文件
        std::ofstream direct(paths_.settingsFile, std::ios::binary | std::ios::trunc);
        if (direct)
        {
            direct.write(body.data(), static_cast<std::streamsize>(body.size()));
            std::filesystem::remove(tmp, ec);
        }
        if (!direct)
        {
            log::Warn("保存设置失败：MoveFileEx 错误码 {}，直接写入也不可用", err);
            return false;
        }
    }
    dirty_ = false;
    return true;
}

void Store::ScanLibraries(const std::vector<std::filesystem::path>& extraRoots)
{
    items_.clear();
    extraRoots_ = extraRoots;  // 保留附加库根路径，删除壁纸时校验目标目录位于库根内

    struct RootSpec
    {
        std::filesystem::path path;
        bool userLibrary;
        const char* label;
    };
    std::vector<RootSpec> roots;
    roots.push_back({paths_.userWallpapers, true, "用户壁纸库"});
    roots.push_back({paths_.builtinWallpapers, false, "内置壁纸库"});
    for (const auto& extra : extraRoots)
    {
        roots.push_back({extra, false, "附加壁纸库"});
    }

    std::size_t failed = 0;
    for (const RootSpec& root : roots)
    {
        std::error_code ec;
        if (!std::filesystem::is_directory(root.path, ec))
        {
            continue;
        }
        std::vector<std::filesystem::path> dirs;
        for (std::filesystem::directory_iterator it(root.path, ec), end; !ec && it != end;
             it.increment(ec))
        {
            std::error_code typeEc;
            if (it->is_directory(typeEc) && !typeEc)
            {
                // 跳过以 '.' 开头的隐藏/临时目录（例如导入过程中的 .tmp-* 暂存目录）
                const std::wstring name = it->path().filename().wstring();
                if (!name.empty() && name.front() == L'.')
                {
                    continue;
                }
                dirs.push_back(it->path());
            }
        }
        std::sort(dirs.begin(), dirs.end());

        for (const auto& dir : dirs)
        {
            lwp::core::WallpaperPackage pkg;
            std::string error;
            if (!lwp::core::LoadWallpaperPackage(dir, pkg, error))
            {
                ++failed;
                log::Warn("跳过无效壁纸包（{}）：{}：{}", root.label, PathUtf8(dir), error);
                continue;
            }
            const bool duplicate = std::any_of(items_.begin(), items_.end(),
                [&](const LibraryItem& item) { return item.pkg.id == pkg.id; });
            if (duplicate)
            {
                log::Warn("壁纸 id 重复，忽略低优先级包：{}（{}）", lwp::text::WideToUtf8(pkg.id),
                          PathUtf8(dir));
                continue;
            }

            LibraryItem item;
            item.dir = dir;
            item.userLibrary = root.userLibrary;
            item.pkg = std::move(pkg);
            if (!customTitles_.empty())
            {
                const auto titleIt = customTitles_.find(item.pkg.id);
                if (titleIt != customTitles_.end() && !titleIt->second.empty())
                {
                    item.pkg.title = titleIt->second;
                }
            }

            std::error_code timeEc;
            std::filesystem::path manifest = dir / L"wallpaper.json";
            auto ft = std::filesystem::last_write_time(manifest, timeEc);
            if (timeEc)
            {
                ft = std::filesystem::last_write_time(dir, timeEc);
            }
            if (!timeEc)
            {
                item.addedAtMs = FileTimeToUnixMs(ft);
            }
            // 给壁纸包根目录补一个绝对规范路径，后面缩略图/生成都用它
            std::error_code absEc;
            auto canonical = std::filesystem::weakly_canonical(dir, absEc);
            if (!absEc)
            {
                item.pkg.root = canonical;
            }
            else
            {
                item.pkg.root = dir;
            }
            items_.push_back(std::move(item));
        }
    }

    EnsureAppliedValid();
    log::Info("壁纸库扫描完成：{} 项（{} 个未通过校验被跳过）", items_.size(), failed);
}

LibraryItem* Store::Find(const std::wstring& id)
{
    for (auto& item : items_)
    {
        if (item.pkg.id == id)
        {
            return &item;
        }
    }
    return nullptr;
}

const LibraryItem* Store::Find(const std::wstring& id) const
{
    for (const auto& item : items_)
    {
        if (item.pkg.id == id)
        {
            return &item;
        }
    }
    return nullptr;
}

LibraryItem* Store::Current()
{
    return appliedId_.empty() ? nullptr : Find(appliedId_);
}

const LibraryItem* Store::Current() const
{
    return appliedId_.empty() ? nullptr : Find(appliedId_);
}

void Store::EnsureAppliedValid()
{
    if (!appliedId_.empty() && Find(appliedId_) != nullptr)
    {
        return;
    }
    const std::wstring wanted = appliedId_;
    if (auto* demo = Find(L"demo-video"))
    {
        appliedId_ = demo->pkg.id;
    }
    else if (!items_.empty())
    {
        appliedId_ = items_.front().pkg.id;
    }
    else
    {
        appliedId_.clear();
    }
    if (appliedId_ != wanted)
    {
        dirty_ = true;
        if (!wanted.empty())
        {
            log::Info("上次应用的壁纸不存在，回退当前壁纸：{}", lwp::text::WideToUtf8(appliedId_));
        }
    }
}

void Store::SetTheme(const std::string& theme)
{
    if (theme != "dark" && theme != "light")
    {
        return;
    }
    if (theme_ != theme)
    {
        theme_ = theme;
        dirty_ = true;
    }
}

bool Store::ApplyWallpaper(const std::wstring& id)
{
    if (Find(id) == nullptr)
    {
        return false;
    }
    if (appliedId_ != id)
    {
        appliedId_ = id;
        dirty_ = true;
    }
    return true;
}

void Store::ClearAppliedWallpaper()
{
    if (!appliedId_.empty())
    {
        appliedId_.clear();
        dirty_ = true;
    }
}

void Store::SetPaused(bool paused)
{
    if (paused_ != paused)
    {
        paused_ = paused;
        dirty_ = true;
    }
}

void Store::SetVolume(int volume)
{
    volume = std::clamp(volume, 0, 100);
    if (volume_ != volume)
    {
        volume_ = volume;
        dirty_ = true;
    }
}

void Store::SetMuted(bool muted)
{
    if (muted_ != muted)
    {
        muted_ = muted;
        dirty_ = true;
    }
}

bool Store::ValidateValue(const lwp::core::PropertyDefinition& def, const lwp::json::Value& in,
                          lwp::json::Value& out) const
{
    if (def.type == "slider")
    {
        if (!in.IsNumber())
        {
            return false;
        }
        double v = in.NumberValue();
        if (!std::isfinite(v))
        {
            return false;
        }
        if (def.step > 0.0)
        {
            v = def.min + std::round((v - def.min) / def.step) * def.step;
        }
        v = std::clamp(v, def.min, def.max);
        out = lwp::json::Value::MakeNumber(v);
        return true;
    }
    if (def.type == "color")
    {
        if (!in.IsString())
        {
            return false;
        }
        std::string s = in.StringValue();
        if (!IsHexColor(s))
        {
            return false;
        }
        out = lwp::json::Value::MakeString(ToLowerAscii(std::move(s)));
        return true;
    }
    if (def.type == "dropdown")
    {
        if (!in.IsString())
        {
            return false;
        }
        const std::string& s = in.StringValue();
        for (const auto& [value, label] : def.options)
        {
            (void)label;
            if (value == s)
            {
                out = lwp::json::Value::MakeString(s);
                return true;
            }
        }
        return false;
    }
    if (def.type == "checkbox")
    {
        if (!in.IsBool())
        {
            return false;
        }
        out = lwp::json::Value::MakeBool(in.BoolValue());
        return true;
    }
    if (def.type == "text" || def.type == "file")
    {
        if (!in.IsString())
        {
            return false;
        }
        std::string s = in.StringValue();
        if (s.size() > 4096)
        {
            s.resize(4096);
        }
        out = lwp::json::Value::MakeString(std::move(s));
        return true;
    }
    return false;
}

void Store::LoadValuesForItem(const LibraryItem& item, lwp::json::Value& out) const
{
    out = lwp::json::Value::MakeObject({});
    const std::string idUtf8 = lwp::text::WideToUtf8(item.pkg.id);
    const lwp::json::Value* section = nullptr;
    if (valuesDoc_.IsObject())
    {
        section = valuesDoc_.Find(idUtf8);
    }
    for (const lwp::core::PropertyDefinition& def : item.pkg.properties)
    {
        lwp::json::Value value = def.defaultValue;
        if (section && section->IsObject())
        {
            if (const lwp::json::Value* saved = section->Find(def.key))
            {
                lwp::json::Value normalized;
                if (ValidateValue(def, *saved, normalized))
                {
                    value = normalized;
                }
                else
                {
                    log::Warn("settings.json 中壁纸 {} 的属性 {} 值非法，回退默认值",
                              idUtf8, def.key);
                }
            }
        }
        out.Set(def.key, value);
    }
}

lwp::json::Value Store::ValuesFor(const LibraryItem& item) const
{
    lwp::json::Value out;
    LoadValuesForItem(item, out);
    return out;
}

bool Store::SetPropertyValue(const LibraryItem& item, const std::string& key,
                             const lwp::json::Value& value)
{
    const lwp::core::PropertyDefinition* def = nullptr;
    for (const auto& candidate : item.pkg.properties)
    {
        if (candidate.key == key)
        {
            def = &candidate;
            break;
        }
    }
    if (!def)
    {
        return false;
    }
    lwp::json::Value normalized;
    if (!ValidateValue(*def, value, normalized))
    {
        log::Warn("拒绝非法的属性值：壁纸 {} 属性 {} = {}", lwp::text::WideToUtf8(item.pkg.id),
                  key, ValueToDebugString(value));
        return false;
    }

    const std::string idUtf8 = lwp::text::WideToUtf8(item.pkg.id);
    lwp::json::Value section = lwp::json::Value::MakeObject({});
    if (valuesDoc_.IsObject())
    {
        if (const lwp::json::Value* existing = valuesDoc_.Find(idUtf8);
            existing && existing->IsObject())
        {
            section = *existing;
        }
    }
    else
    {
        valuesDoc_ = lwp::json::Value::MakeObject({});
    }
    section.Set(key, normalized);
    valuesDoc_.Set(idUtf8, section);
    dirty_ = true;
    return true;
}

bool Store::ImportLibraryDir(const std::vector<std::filesystem::path>& extraRoots,
                             const std::filesystem::path& sourceDir, std::wstring& outId,
                             std::string& error)
{
    lwp::core::WallpaperPackage pkg;
    if (!lwp::core::LoadWallpaperPackage(sourceDir, pkg, error))
    {
        error = "壁纸包校验失败：" + error;
        return false;
    }

    const std::wstring folder = SafeFolderName(pkg.id);
    const std::filesystem::path dest = paths_.userWallpapers / folder;

    std::error_code ec;
    std::filesystem::create_directories(paths_.userWallpapers, ec);
    if (ec)
    {
        error = "无法创建用户壁纸库目录：" + PathUtf8(paths_.userWallpapers);
        return false;
    }
    std::filesystem::remove_all(dest, ec);
    if (ec)
    {
        error = "无法覆盖已有壁纸包目录：" + PathUtf8(dest);
        return false;
    }
    std::filesystem::create_directories(dest, ec);
    if (ec)
    {
        error = "无法创建导入目录：" + PathUtf8(dest);
        return false;
    }

    // 递归复制（跳过符号链接，避免把用户目录外的东西带进来）
    auto cleanup = [&]() {
        std::error_code rmEc;
        std::filesystem::remove_all(dest, rmEc);
    };
    std::filesystem::recursive_directory_iterator it(
        sourceDir, std::filesystem::directory_options::skip_permission_denied, ec);
    const std::filesystem::recursive_directory_iterator end;
    for (; !ec && it != end; it.increment(ec))
    {
        const auto& entry = *it;
        std::error_code typeEc;
        if (entry.is_symlink(typeEc))
        {
            continue;
        }
        const auto rel = std::filesystem::relative(entry.path(), sourceDir, ec);
        if (ec)
        {
            break;
        }
        const auto target = dest / rel;
        if (entry.is_directory(typeEc))
        {
            std::filesystem::create_directories(target, ec);
            if (ec)
            {
                break;
            }
        }
        else if (entry.is_regular_file(typeEc))
        {
            std::filesystem::create_directories(target.parent_path(), ec);
            if (ec)
            {
                break;
            }
            std::filesystem::copy_file(entry.path(), target,
                                       std::filesystem::copy_options::overwrite_existing, ec);
            if (ec)
            {
                break;
            }
        }
    }
    if (ec)
    {
        error = "复制壁纸包失败：" + ec.message() + "（" + PathUtf8(dest) + "）";
        cleanup();
        return false;
    }

    // 对复制后的目录再校验一次，确认复制完整（例如必需文件都在）
    lwp::core::WallpaperPackage copied;
    std::string copiedErr;
    if (!lwp::core::LoadWallpaperPackage(dest, copied, copiedErr))
    {
        error = "复制后的壁纸包校验失败：" + copiedErr;
        cleanup();
        return false;
    }

    outId = copied.id;
    ScanLibraries(extraRoots);
    log::Info("壁纸包已导入到用户壁纸库：id={} 目录={}", lwp::text::WideToUtf8(outId),
              PathUtf8(dest));
    return true;
}

std::wstring Store::MakeUniqueWallpaperId(const std::wstring& stem) const
{
    std::wstring base;
    base.reserve(stem.size());
    for (wchar_t c : stem)
    {
        if (IsCharAlphaNumericW(c) || c == L'-' || c == L'_')
        {
            base.push_back(static_cast<wchar_t>(std::towlower(c)));
        }
        else
        {
            base.push_back(L'_');
        }
    }
    while (!base.empty() && (base.back() == L'_' || base.back() == L'-'))
    {
        base.pop_back();
    }
    while (!base.empty() && (base.front() == L'_' || base.front() == L'-'))
    {
        base.erase(base.begin());
    }
    if (base.empty())
    {
        base = L"wallpaper";
    }
    if (base.size() > 48)
    {
        base.resize(48);
    }

    auto taken = [&](const std::wstring& candidate) {
        const std::wstring lower = ToLowerWide(candidate);
        for (const auto& item : items_)
        {
            if (ToLowerWide(item.pkg.id) == lower)
            {
                return true;
            }
        }
        std::error_code ec;
        return std::filesystem::exists(paths_.userWallpapers / SafeFolderName(candidate), ec);
    };

    if (!taken(base))
    {
        return base;
    }
    for (int n = 2; n < 10000; ++n)
    {
        std::wstring candidate = base + L"-" + std::to_wstring(n);
        if (!taken(candidate))
        {
            return candidate;
        }
    }
    return base + L"-" + std::to_wstring(GetTickCount64());
}

bool Store::ImportSingleFile(const std::vector<std::filesystem::path>& extraRoots,
                             const std::filesystem::path& sourceFile, std::wstring& outId,
                             std::string& error)
{
    error.clear();
    std::error_code ec;
    if (!std::filesystem::is_regular_file(sourceFile, ec))
    {
        error = "文件不存在或不是普通文件：" + PathUtf8(sourceFile);
        return false;
    }
    const std::wstring type = DetectSingleWallpaperFileType(sourceFile, error);
    if (type.empty())
    {
        return false;
    }
    const std::uintmax_t fileSize = std::filesystem::file_size(sourceFile, ec);
    if (ec || fileSize == 0)
    {
        error = "文件为空或无法读取：" + PathUtf8(sourceFile);
        return false;
    }

    const std::filesystem::path parentDir = sourceFile.parent_path();
    if (type == L"web")
    {
        // 所选 HTML 位于已有壁纸包目录中：按整个壁纸包目录导入
        if (std::filesystem::exists(parentDir / L"wallpaper.json", ec))
        {
            log::Info("所选 HTML 位于已有壁纸包目录中，按壁纸包导入：{}", PathUtf8(parentDir));
            return ImportLibraryDir(extraRoots, parentDir, outId, error);
        }
        // 防止整体复制包含壁纸库自身的上层目录（例如直接选了项目根目录里的 HTML）：
        // 暂存目录在壁纸库内，递归复制会把自己也算进去。
        if (IsPathSameOrInside(paths_.userWallpapers, parentDir))
        {
            error = "所选 HTML 所在的文件夹包含了壁纸库目录，无法整体复制；请把 HTML "
                    "放到独立文件夹中，或使用「导入壁纸包文件夹」";
            return false;
        }
    }

    const std::wstring stem = sourceFile.stem().wstring();
    const std::wstring title = stem.empty() ? L"wallpaper" : stem;
    const std::wstring id = MakeUniqueWallpaperId(title);
    const std::wstring entryName = sourceFile.filename().wstring();

    std::filesystem::create_directories(paths_.userWallpapers, ec);
    if (ec)
    {
        error = "无法创建用户壁纸库目录：" + PathUtf8(paths_.userWallpapers);
        return false;
    }

    // 壁纸库内的隐藏暂存目录（ScanLibraries 会跳过 '.' 开头的目录）
    std::filesystem::path staging;
    for (int attempt = 0; attempt < 32; ++attempt)
    {
        const std::wstring name = L".tmp-" + std::to_wstring(GetCurrentProcessId()) + L"-" +
                                  std::to_wstring(GetTickCount64()) + L"-" +
                                  std::to_wstring(attempt);
        staging = paths_.userWallpapers / name;
        ec.clear();
        if (!std::filesystem::exists(staging, ec))
        {
            std::filesystem::create_directories(staging, ec);
            break;
        }
    }
    if (ec || staging.empty() || !std::filesystem::is_directory(staging, ec))
    {
        error = "无法创建导入临时目录：" + PathUtf8(staging);
        return false;
    }
    auto cleanupStaging = [&]() {
        std::error_code rmEc;
        std::filesystem::remove_all(staging, rmEc);
    };

    if (type == L"web")
    {
        // Lively 做法：HTML 连同所在文件夹整体复制，保留相对路径的 CSS/JS/图片等资源
        if (!CopyDirectoryContents(parentDir, staging, error))
        {
            cleanupStaging();
            return false;
        }
    }
    else
    {
        std::filesystem::copy_file(sourceFile, staging / entryName,
                                   std::filesystem::copy_options::none, ec);
        if (ec)
        {
            error = "复制文件失败：" + ec.message() + "（" + PathUtf8(sourceFile) + "）";
            cleanupStaging();
            return false;
        }
    }

    // 生成壁纸包清单 wallpaper.json
    {
        using lwp::json::Value;
        Value manifest = Value::MakeObject({});
        manifest.Set("version", Value::MakeNumber(1));
        manifest.Set("id", Value::MakeString(lwp::text::WideToUtf8(id)));
        manifest.Set("title", Value::MakeString(lwp::text::WideToUtf8(title)));
        manifest.Set("type", Value::MakeString(lwp::text::WideToUtf8(type)));
        manifest.Set("entry", Value::MakeString(lwp::text::WideToUtf8(entryName)));
        if (type == L"image" || type == L"gif")
        {
            // 缩略图直接指向源文件：UI 侧走 WIC 缩放缓存（GIF 取首帧）
            manifest.Set("thumbnail", Value::MakeString(lwp::text::WideToUtf8(entryName)));
        }
        if (type == L"video" || type == L"gif")
        {
            Value args = Value::MakeObject({});
            args.Set("loop", Value::MakeBool(true));
            args.Set("muted", Value::MakeBool(true));
            manifest.Set("arguments", std::move(args));
        }
        const std::string body = lwp::json::Serialize(manifest);
        std::ofstream out(staging / L"wallpaper.json", std::ios::binary | std::ios::trunc);
        out.write(body.data(), static_cast<std::streamsize>(body.size()));
        if (!out.good())
        {
            error = "写入 wallpaper.json 失败";
            cleanupStaging();
            return false;
        }
    }

    lwp::core::WallpaperPackage staged;
    std::string stagedErr;
    if (!lwp::core::LoadWallpaperPackage(staging, staged, stagedErr))
    {
        error = "生成的壁纸包校验失败：" + stagedErr;
        cleanupStaging();
        return false;
    }

    const std::filesystem::path dest = paths_.userWallpapers / SafeFolderName(id);
    ec.clear();
    if (std::filesystem::exists(dest, ec))
    {
        error = "目标壁纸目录已存在：" + PathUtf8(dest);
        cleanupStaging();
        return false;
    }
    std::filesystem::rename(staging, dest, ec);
    if (ec)
    {
        error = "完成导入失败（重命名目录）：" + ec.message();
        cleanupStaging();
        return false;
    }

    outId = id;
    ScanLibraries(extraRoots);
    log::Info("壁纸文件已导入：id={} type={} 源={} 目录={}", lwp::text::WideToUtf8(outId),
              lwp::text::WideToUtf8(type), PathUtf8(sourceFile), PathUtf8(dest));
    return true;
}

bool Store::SetWallpaperDir(const std::filesystem::path& newDir, bool migrateExisting,
                            std::string& error)
{
    error.clear();
    std::error_code ec;
    if (newDir.empty())
    {
        error = "未指定新位置";
        return false;
    }
    std::filesystem::path target = newDir;
    if (target.is_relative())
    {
        target = paths_.exeDir / target;
    }
    const std::filesystem::path canonical = std::filesystem::weakly_canonical(target, ec);
    if (!ec)
    {
        target = canonical;
    }
    ec.clear();
    std::filesystem::create_directories(target, ec);
    if (ec || !std::filesystem::is_directory(target, ec))
    {
        error = "无法创建或访问新壁纸库目录：" + PathUtf8(target);
        return false;
    }

    const std::filesystem::path oldDir = paths_.userWallpapers;
    if (PathsEqual(oldDir, target))
    {
        error = "新位置与当前壁纸库位置相同";
        return false;
    }

    struct MovedItem
    {
        std::filesystem::path from;
        std::filesystem::path to;
    };
    std::vector<MovedItem> moved;
    auto rollback = [&]() {
        for (auto it = moved.rbegin(); it != moved.rend(); ++it)
        {
            std::string rbError;
            MovePath(it->to, it->from, rbError);
        }
    };

    if (migrateExisting && std::filesystem::is_directory(oldDir, ec))
    {
        std::vector<std::filesystem::path> entries;
        for (std::filesystem::directory_iterator it(oldDir, ec), end; !ec && it != end;
             it.increment(ec))
        {
            entries.push_back(it->path());
        }
        if (ec)
        {
            error = "读取当前壁纸库目录失败：" + ec.message();
            return false;
        }
        for (const auto& src : entries)
        {
            const std::filesystem::path dst = target / src.filename();
            std::error_code existsEc;
            if (std::filesystem::exists(dst, existsEc))
            {
                error = "新位置已存在同名项，无法迁移：" + PathUtf8(dst);
                rollback();
                return false;
            }
            std::string moveError;
            if (!MovePath(src, dst, moveError))
            {
                error = "迁移壁纸失败：" + moveError;
                rollback();
                return false;
            }
            moved.push_back({src, dst});
        }
    }

    paths_.userWallpapers = target;
    customWallpaperDir_ = target.wstring();
    dirty_ = true;
    return true;
}

bool Store::RenameWallpaper(const std::wstring& id, const std::wstring& newTitle,
                            std::string& error)
{
    error.clear();
    std::wstring title;
    title.reserve(newTitle.size());
    for (wchar_t c : newTitle)
    {
        title.push_back((c == L'\r' || c == L'\n' || c == L'\t') ? L' ' : c);
    }
    auto isSpace = [](wchar_t c) { return c == L' ' || c == L'\t' || c == 0x3000; };
    while (!title.empty() && isSpace(title.front()))
    {
        title.erase(title.begin());
    }
    while (!title.empty() && isSpace(title.back()))
    {
        title.pop_back();
    }
    if (title.empty())
    {
        error = "壁纸名称不能为空";
        return false;
    }
    if (title.size() > 64)
    {
        error = "壁纸名称过长（最多 64 个字符）";
        return false;
    }
    for (wchar_t c : title)
    {
        if (c < 0x20)
        {
            error = "壁纸名称包含非法控制字符";
            return false;
        }
    }
    LibraryItem* item = Find(id);
    if (!item)
    {
        error = "未找到壁纸";
        return false;
    }
    if (item->pkg.title != title)
    {
        item->pkg.title = title;
        customTitles_[id] = title;
        dirty_ = true;
    }
    return true;
}

bool Store::SetFpsLimit(int fps)
{
    if (!(fps == 0 || (fps >= 5 && fps <= 240)))
    {
        return false;
    }
    if (fpsLimit_ != fps)
    {
        fpsLimit_ = fps;
        dirty_ = true;
    }
    return true;
}

bool Store::SetFavorite(const std::wstring& id, bool favorite)
{
    if (Find(id) == nullptr)
    {
        return false;
    }
    if (favorite)
    {
        if (favorites_.insert(id).second)
        {
            dirty_ = true;
        }
    }
    else
    {
        if (favorites_.erase(id) > 0)
        {
            dirty_ = true;
        }
    }
    return true;
}

bool Store::DeleteWallpaper(const std::wstring& id, std::string& error, std::wstring& outTitle)
{
    error.clear();
    outTitle.clear();
    LibraryItem* item = Find(id);
    if (!item)
    {
        error = "未找到壁纸";
        return false;
    }
    const std::filesystem::path dir = item->dir;
    if (dir.empty())
    {
        error = "壁纸目录为空";
        return false;
    }
    // 安全校验：只允许物理删除位于已知壁纸库根目录之下的子目录（拒绝根目录本身/库外路径）
    bool insideLibraryRoot = false;
    auto checkRoot = [&](const std::filesystem::path& root) {
        if (root.empty() || dir.empty())
        {
            return;
        }
        if (PathsEqual(dir, root))
        {
            return;
        }
        if (IsPathSameOrInside(dir, root))
        {
            insideLibraryRoot = true;
        }
    };
    checkRoot(paths_.userWallpapers);
    checkRoot(paths_.builtinWallpapers);
    for (const auto& extra : extraRoots_)
    {
        checkRoot(extra);
    }
    if (!insideLibraryRoot)
    {
        error = "拒绝删除：壁纸目录不在已知壁纸库路径内";
        return false;
    }
    std::error_code ec;
    if (!std::filesystem::is_directory(dir, ec) || ec)
    {
        error = "壁纸目录不存在或不可访问";
        return false;
    }

    outTitle = item->pkg.title;
    std::filesystem::remove_all(dir, ec);
    if (ec)
    {
        error = "删除壁纸目录失败：" + ec.message();
        outTitle.clear();
        return false;
    }
    std::error_code existsEc;
    if (std::filesystem::exists(dir, existsEc) && !existsEc)
    {
        error = "删除未完成（文件可能被占用）";
        outTitle.clear();
        return false;
    }

    // 清理该壁纸在设置里的条目（标题覆盖/属性值/收藏），再从内存列表移除
    customTitles_.erase(id);
    favorites_.erase(id);
    if (valuesDoc_.IsObject())
    {
        const std::string key = lwp::text::WideToUtf8(id);
        lwp::json::Value next = lwp::json::Value::MakeObject({});
        for (const auto& [k, v] : valuesDoc_.ObjectValue())
        {
            if (k != key)
            {
                next.Set(k, v);
            }
        }
        valuesDoc_ = std::move(next);
    }
    items_.erase(std::remove_if(items_.begin(), items_.end(),
                                [&](const LibraryItem& lib) { return lib.pkg.id == id; }),
                 items_.end());
    dirty_ = true;
    log::Info("已物理删除壁纸目录：{}（{}）", PathUtf8(dir), lwp::text::WideToUtf8(outTitle));
    return true;
}

std::wstring DetectSingleWallpaperFileType(const std::filesystem::path& file, std::string& error)
{
    error.clear();
    const std::wstring ext = LowerExtension(file);
    if (IsStaticImageExt(ext))
    {
        return L"image";
    }
    if (ext == L".gif")
    {
        return L"gif";
    }
    if (IsVideoExt(ext))
    {
        return L"video";
    }
    if (ext == L".html" || ext == L".htm")
    {
        return L"web";
    }
    error = "不支持的文件类型（" + (ext.empty() ? std::string("无扩展名") : lwp::text::WideToUtf8(ext)) +
            "）；支持：jpg/jpeg/png/bmp/tif/tiff/gif/mp4/webm/mkv/mov/m4v/avi/html/htm";
    return {};
}

std::string ValueToDebugString(const lwp::json::Value& value)
{
    std::string s = lwp::json::Serialize(value);
    if (s.size() > 120)
    {
        s.resize(120);
        s += "…";
    }
    return s;
}

}  // namespace mslwp::ui
