// ============================================================================
//  core/wallpaper_package 实现
//
//  阅读顺序：
//    LoadWallpaperPackage()  入口：判断是 manifest 包还是旧用法临时包
//      ├─ LoadFromManifest() 解析 wallpaper.json 并逐字段校验
//      └─ MakeAdHocPackage() 兼容旧的 --wallpaper 单文件/目录用法
//    公共校验：NormalizeRelativePath() 阻止 ".." / 绝对路径逃逸；
//    必需文件存在性、权限白名单也在这里检查。
// ============================================================================

#include "core/wallpaper_package.h"

#include "common/json.h"
#include "common/log.h"
#include "common/text.h"

#include <windows.h>
#include <shellapi.h>

#include <algorithm>
#include <cwctype>
#include <fstream>
#include <format>
#include <system_error>
#include <utility>

namespace lwp::core {
namespace {

constexpr std::streamoff kMaxManifestBytes = 1024 * 1024;  // wallpaper.json 最大 1 MiB

// manifest 允许出现的权限名单（与文档一致；未知权限直接判为校验失败，避免拼写错误被静默忽略）
constexpr std::wstring_view kKnownPermissions[] = {
    L"pointer",
    L"keyboard",
    L"microphone",
    L"network",
    L"system-audio",
};

std::string PathUtf8(const std::filesystem::path& path)
{
    return text::WideToUtf8(path.wstring());
}

// 把包内相对路径规范化（统一成 '/' 分隔）并做安全检查：
//   - 拒绝空路径、绝对路径、盘符/UNC、包含 ".." 的路径、包含 NUL 的路径；
//   - 折叠 "." 与重复的 '/'；结果为空（例如只有 "."）也拒绝。
// 注意：这里只做词法检查，不访问文件系统。
bool NormalizeRelativePath(std::wstring_view raw, std::wstring& out)
{
    if (raw.empty())
    {
        return false;
    }
    std::wstring normalized;
    normalized.reserve(raw.size());
    for (const wchar_t c : raw)
    {
        if (c == L'\0')
        {
            return false;
        }
        normalized.push_back(c == L'\\' ? L'/' : c);
    }
    // 绝对路径（以 '/' 开头）或带盘符（"C:..."）一律拒绝
    if (normalized.front() == L'/')
    {
        return false;
    }
    if (normalized.size() >= 2 && normalized[1] == L':')
    {
        return false;
    }

    std::vector<std::wstring> parts;
    std::size_t start = 0;
    while (start <= normalized.size())
    {
        std::size_t slash = normalized.find(L'/', start);
        if (slash == std::wstring::npos)
        {
            slash = normalized.size();
        }
        std::wstring part = normalized.substr(start, slash - start);
        if (part == L"..")
        {
            return false;  // 不允许跳出包根目录
        }
        if (!part.empty() && part != L".")
        {
            parts.push_back(std::move(part));
        }
        start = slash + 1;
    }
    if (parts.empty())
    {
        return false;
    }

    std::wstring result;
    for (std::size_t i = 0; i < parts.size(); ++i)
    {
        if (i > 0)
        {
            result.push_back(L'/');
        }
        result += parts[i];
    }
    out = std::move(result);
    return true;
}

// 读取整个文本文件（UTF-8），限制大小避免误选巨大文件拖垮启动
bool ReadTextFile(const std::filesystem::path& path, std::string& out, std::string& error)
{
    std::ifstream file(path, std::ios::binary);
    if (!file)
    {
        error = "无法打开文件：" + PathUtf8(path);
        return false;
    }
    file.seekg(0, std::ios::end);
    const std::streamoff size = file.tellg();
    if (size < 0)
    {
        error = "无法读取文件大小：" + PathUtf8(path);
        return false;
    }
    if (size > kMaxManifestBytes)
    {
        error = "文件过大（超过 1 MiB）：" + PathUtf8(path);
        return false;
    }
    file.seekg(0, std::ios::beg);
    out.resize(static_cast<std::size_t>(size));
    if (size > 0 && !file.read(out.data(), size))
    {
        error = "读取文件失败：" + PathUtf8(path);
        return false;
    }
    return true;
}

bool IsKnownPermission(std::wstring_view permission)
{
    for (const std::wstring_view known : kKnownPermissions)
    {
        if (known == permission)
        {
            return true;
        }
    }
    return false;
}

// 按 manifest 解析 arguments 字段（只处理 type=video 用到的播放参数；未知字段仅告警）
bool ParseArguments(const json::Value& args, const std::filesystem::path& manifestPath,
                    WallpaperPackage& out, std::string& error)
{
    for (const auto& [key, value] : args.ObjectValue())
    {
        if (key == "loop")
        {
            if (!value.IsBool())
            {
                error = "wallpaper.json 字段 arguments.loop 必须是布尔值";
                return false;
            }
            out.video.loop = value.BoolValue();
        }
        else if (key == "muted")
        {
            if (!value.IsBool())
            {
                error = "wallpaper.json 字段 arguments.muted 必须是布尔值";
                return false;
            }
            out.video.muted = value.BoolValue();
        }
        else if (key == "hwdec")
        {
            if (!value.IsString() || value.StringValue().empty())
            {
                error = "wallpaper.json 字段 arguments.hwdec 必须是非空字符串";
                return false;
            }
            out.video.hwdec = text::Utf8ToWide(value.StringValue());
        }
        else if (key == "mpvArgs")
        {
            if (!value.IsArray())
            {
                error = "wallpaper.json 字段 arguments.mpvArgs 必须是字符串数组";
                return false;
            }
            for (const json::Value& item : value.ArrayValue())
            {
                if (!item.IsString())
                {
                    error = "wallpaper.json 字段 arguments.mpvArgs 的元素必须是字符串";
                    return false;
                }
                out.video.extraArgs.push_back(text::Utf8ToWide(item.StringValue()));
            }
        }
        else
        {
            log::Warn("wallpaper.json（{}）：忽略未知的 arguments 字段 \"{}\"",
                      PathUtf8(manifestPath), key);
        }
    }
    return true;
}

// 颜色字符串格式：#RRGGBB（6 位十六进制）
bool IsHexColor(std::string_view text)
{
    if (text.size() != 7 || text[0] != '#')
    {
        return false;
    }
    for (std::size_t i = 1; i < 7; ++i)
    {
        const char c = text[i];
        const bool hex = (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') ||
                         (c >= 'A' && c <= 'F');
        if (!hex)
        {
            return false;
        }
    }
    return true;
}

// 解析并校验 properties 定义（格式见 wallpaper_package.h 顶部说明）
bool ParseProperties(const json::Value& properties, WallpaperPackage& out, std::string& error)
{
    for (const auto& [key, defVal] : properties.ObjectValue())
    {
        if (key.empty())
        {
            error = "wallpaper.json 的 properties 包含空字段名";
            return false;
        }
        if (!defVal.IsObject())
        {
            error = std::format("wallpaper.json 的属性 \"{}\" 定义必须是对象", key);
            return false;
        }
        for (const PropertyDefinition& existing : out.properties)
        {
            if (existing.key == key)
            {
                error = std::format("wallpaper.json 的属性 \"{}\" 重复定义", key);
                return false;
            }
        }

        PropertyDefinition def;
        def.key = key;
        const json::Value* typeVal = defVal.Find("type");
        if (!typeVal || !typeVal->IsString() || typeVal->StringValue().empty())
        {
            error = std::format("wallpaper.json 的属性 \"{}\" 缺少非空字符串字段 type", key);
            return false;
        }
        def.type = typeVal->StringValue();
        const json::Value* labelVal = defVal.Find("label");
        if (labelVal)
        {
            if (!labelVal->IsString())
            {
                error = std::format("wallpaper.json 的属性 \"{}\" 字段 label 必须是字符串", key);
                return false;
            }
            def.label = labelVal->StringValue();
        }
        if (def.label.empty())
        {
            def.label = def.key;
        }

        const json::Value* defaultVal = defVal.Find("default");
        if (def.type == "slider")
        {
            const json::Value* minVal = defVal.Find("min");
            const json::Value* maxVal = defVal.Find("max");
            const json::Value* stepVal = defVal.Find("step");
            if (!minVal || !minVal->IsNumber() || !maxVal || !maxVal->IsNumber())
            {
                error = std::format("wallpaper.json 的属性 \"{}\"（slider）缺少数字字段 min/max",
                                    key);
                return false;
            }
            def.min = minVal->NumberValue();
            def.max = maxVal->NumberValue();
            if (!(def.min < def.max))
            {
                error = std::format("wallpaper.json 的属性 \"{}\"（slider）需要 min < max", key);
                return false;
            }
            if (stepVal)
            {
                if (!stepVal->IsNumber() || stepVal->NumberValue() < 0.0)
                {
                    error = std::format(
                        "wallpaper.json 的属性 \"{}\"（slider）的 step 必须是非负数字", key);
                    return false;
                }
                def.step = stepVal->NumberValue();
            }
            if (!defaultVal || !defaultVal->IsNumber())
            {
                error = std::format("wallpaper.json 的属性 \"{}\"（slider）缺少数字字段 default",
                                    key);
                return false;
            }
            const double value = defaultVal->NumberValue();
            if (value < def.min || value > def.max)
            {
                error = std::format(
                    "wallpaper.json 的属性 \"{}\"（slider）default 超出 [min,max] 范围", key);
                return false;
            }
            def.defaultValue = json::Value::MakeNumber(value);
        }
        else if (def.type == "color")
        {
            if (!defaultVal || !defaultVal->IsString() || !IsHexColor(defaultVal->StringValue()))
            {
                error = std::format(
                    "wallpaper.json 的属性 \"{}\"（color）的 default 必须是 #RRGGBB 字符串", key);
                return false;
            }
            def.defaultValue = json::Value::MakeString(defaultVal->StringValue());
        }
        else if (def.type == "dropdown")
        {
            const json::Value* optionsVal = defVal.Find("options");
            if (!optionsVal || !optionsVal->IsArray() || optionsVal->ArrayValue().empty())
            {
                error = std::format(
                    "wallpaper.json 的属性 \"{}\"（dropdown）缺少非空数组 options", key);
                return false;
            }
            for (const json::Value& option : optionsVal->ArrayValue())
            {
                std::string value;
                std::string label;
                if (option.IsString())
                {
                    value = option.StringValue();
                    label = value;
                }
                else if (option.IsObject())
                {
                    const json::Value* valueVal = option.Find("value");
                    if (!valueVal || !valueVal->IsString() || valueVal->StringValue().empty())
                    {
                        error = std::format(
                            "wallpaper.json 的属性 \"{}\"（dropdown）的选项缺少字符串 value", key);
                        return false;
                    }
                    value = valueVal->StringValue();
                    const json::Value* optLabel = option.Find("label");
                    if (optLabel && optLabel->IsString())
                    {
                        label = optLabel->StringValue();
                    }
                    if (label.empty())
                    {
                        label = value;
                    }
                }
                else
                {
                    error = std::format(
                        "wallpaper.json 的属性 \"{}\"（dropdown）的选项必须是字符串或对象", key);
                    return false;
                }
                for (const auto& existingOption : def.options)
                {
                    if (existingOption.first == value)
                    {
                        error = std::format(
                            "wallpaper.json 的属性 \"{}\"（dropdown）存在重复选项值：{}", key,
                            value);
                        return false;
                    }
                }
                def.options.emplace_back(std::move(value), std::move(label));
            }
            if (!defaultVal || !defaultVal->IsString())
            {
                error = std::format(
                    "wallpaper.json 的属性 \"{}\"（dropdown）缺少字符串字段 default", key);
                return false;
            }
            bool defaultFound = false;
            for (const auto& option : def.options)
            {
                if (option.first == defaultVal->StringValue())
                {
                    defaultFound = true;
                    break;
                }
            }
            if (!defaultFound)
            {
                error = std::format(
                    "wallpaper.json 的属性 \"{}\"（dropdown）default 不在 options 中", key);
                return false;
            }
            def.defaultValue = json::Value::MakeString(defaultVal->StringValue());
        }
        else if (def.type == "checkbox")
        {
            if (defaultVal)
            {
                if (!defaultVal->IsBool())
                {
                    error = std::format(
                        "wallpaper.json 的属性 \"{}\"（checkbox）的 default 必须是布尔值", key);
                    return false;
                }
                def.defaultValue = json::Value::MakeBool(defaultVal->BoolValue());
            }
            else
            {
                def.defaultValue = json::Value::MakeBool(false);
            }
        }
        else if (def.type == "text" || def.type == "file")
        {
            if (defaultVal)
            {
                if (!defaultVal->IsString())
                {
                    error = std::format(
                        "wallpaper.json 的属性 \"{}\"（{}）的 default 必须是字符串", key,
                        def.type);
                    return false;
                }
                def.defaultValue = json::Value::MakeString(defaultVal->StringValue());
            }
            else
            {
                def.defaultValue = json::Value::MakeString("");
            }
        }
        else
        {
            error = std::format(
                "wallpaper.json 的属性 \"{}\" type 不支持：{}（支持 slider/color/dropdown/checkbox/text/file）",
                key, def.type);
            return false;
        }
        out.properties.push_back(std::move(def));
    }
    return true;
}

// 解析并校验 wallpaper.json（manifest 模式）
bool LoadFromManifest(const std::filesystem::path& root, const std::filesystem::path& manifestPath,
                      WallpaperPackage& out, std::string& error)
{
    std::string text;
    if (!ReadTextFile(manifestPath, text, error))
    {
        return false;
    }

    json::Value doc;
    json::ParseError parseError;
    if (!json::Parse(text, doc, &parseError))
    {
        error = std::format("wallpaper.json 解析失败（偏移 {}）：{}", parseError.offset,
                            parseError.message);
        return false;
    }
    if (!doc.IsObject())
    {
        error = "wallpaper.json 顶层必须是对象";
        return false;
    }

    // version：必须为 1（未来格式升级时在这里拒绝旧版本）
    const json::Value* version = doc.Find("version");
    if (!version || !version->IsNumber())
    {
        error = "wallpaper.json 缺少数字字段 version";
        return false;
    }
    if (version->IntValue(-1) != 1)
    {
        error = std::format("不支持的壁纸包版本：{:g}（当前仅支持 1）", version->NumberValue());
        return false;
    }

    // id
    const json::Value* id = doc.Find("id");
    if (!id || !id->IsString() || id->StringValue().empty())
    {
        error = "wallpaper.json 缺少非空字符串字段 id";
        return false;
    }
    out.id = text::Utf8ToWide(id->StringValue());

    // title：可选，缺省回退到 id
    const json::Value* title = doc.Find("title");
    if (title)
    {
        if (!title->IsString())
        {
            error = "wallpaper.json 字段 title 必须是字符串";
            return false;
        }
        out.title = text::Utf8ToWide(title->StringValue());
    }
    if (out.title.empty())
    {
        out.title = out.id;
    }

    // type：非空字符串；具体是否受支持由 PlayerRegistry 判断
    const json::Value* type = doc.Find("type");
    if (!type || !type->IsString() || type->StringValue().empty())
    {
        error = "wallpaper.json 缺少非空字符串字段 type";
        return false;
    }
    out.type = text::Utf8ToWide(type->StringValue());

    // entry：必须是包内相对路径，且指向一个存在的普通文件
    const json::Value* entry = doc.Find("entry");
    if (!entry || !entry->IsString() || entry->StringValue().empty())
    {
        error = "wallpaper.json 缺少非空字符串字段 entry";
        return false;
    }
    if (!NormalizeRelativePath(text::Utf8ToWide(entry->StringValue()), out.entry))
    {
        error = "wallpaper.json 的 entry 必须是包内相对路径（不能是绝对路径或包含 ..）：" +
                entry->StringValue();
        return false;
    }

    out.root = root;
    std::error_code ec;
    if (!std::filesystem::is_regular_file(out.EntryPath(), ec))
    {
        error = "壁纸入口文件不存在：" + entry->StringValue();
        return false;
    }

    // thumbnail：可选预览图（相对路径）；不要求一定存在，缺失只告警
    const json::Value* thumbnail = doc.Find("thumbnail");
    if (thumbnail)
    {
        if (!thumbnail->IsString())
        {
            error = "wallpaper.json 字段 thumbnail 必须是字符串";
            return false;
        }
        if (!thumbnail->StringValue().empty())
        {
            if (!NormalizeRelativePath(text::Utf8ToWide(thumbnail->StringValue()), out.thumbnail))
            {
                error = "wallpaper.json 的 thumbnail 必须是包内相对路径：" +
                        thumbnail->StringValue();
                return false;
            }
            if (!std::filesystem::exists(out.Resolve(out.thumbnail), ec))
            {
                log::Warn("wallpaper.json（{}）：thumbnail 文件不存在，已忽略：{}",
                          PathUtf8(manifestPath), thumbnail->StringValue());
            }
        }
    }

    // requiredFiles：入口之外的必需文件（例如 demo-video 的 video.mp4）
    const json::Value* required = doc.Find("requiredFiles");
    if (required)
    {
        if (!required->IsArray())
        {
            error = "wallpaper.json 字段 requiredFiles 必须是字符串数组";
            return false;
        }
        for (const json::Value& item : required->ArrayValue())
        {
            if (!item.IsString() || item.StringValue().empty())
            {
                error = "wallpaper.json 字段 requiredFiles 的元素必须是非空字符串";
                return false;
            }
            std::wstring relative;
            if (!NormalizeRelativePath(text::Utf8ToWide(item.StringValue()), relative))
            {
                error = "wallpaper.json 的 requiredFiles 包含非法相对路径：" + item.StringValue();
                return false;
            }
            if (!std::filesystem::exists(out.Resolve(relative), ec))
            {
                error = "壁纸包缺少必需文件：" + item.StringValue();
                return false;
            }
            out.requiredFiles.push_back(std::move(relative));
        }
    }

    // permissions：权限白名单，默认空（全部拒绝）
    const json::Value* permissions = doc.Find("permissions");
    if (permissions)
    {
        if (!permissions->IsArray())
        {
            error = "wallpaper.json 字段 permissions 必须是字符串数组";
            return false;
        }
        for (const json::Value& item : permissions->ArrayValue())
        {
            if (!item.IsString() || item.StringValue().empty())
            {
                error = "wallpaper.json 字段 permissions 的元素必须是非空字符串";
                return false;
            }
            const std::wstring permission = text::Utf8ToWide(item.StringValue());
            if (!IsKnownPermission(permission))
            {
                error = "wallpaper.json 的 permissions 包含未知权限：" + item.StringValue() +
                        "（支持：pointer/keyboard/microphone/network/system-audio）";
                return false;
            }
            if (std::find(out.permissions.begin(), out.permissions.end(), permission) ==
                out.permissions.end())
            {
                out.permissions.push_back(permission);
            }
        }
    }

    // properties：用户可调属性定义（Step 3 解析并校验；值由 PropertyStore 持久化）
    const json::Value* properties = doc.Find("properties");
    if (properties)
    {
        if (!properties->IsObject())
        {
            error = "wallpaper.json 字段 properties 必须是对象";
            return false;
        }
        if (!ParseProperties(*properties, out, error))
        {
            return false;
        }
    }

    // arguments：播放参数
    const json::Value* arguments = doc.Find("arguments");
    if (arguments)
    {
        if (!arguments->IsObject())
        {
            error = "wallpaper.json 字段 arguments 必须是对象";
            return false;
        }
        if (!ParseArguments(*arguments, manifestPath, out, error))
        {
            return false;
        }
    }

    out.fromManifest = true;
    return true;
}

// 旧用法兼容：根据单个文件/目录推断一个临时 web/video 包（没有 wallpaper.json）
bool MakeAdHocPackage(const std::filesystem::path& target, bool isDirectory, WallpaperPackage& out,
                      std::string& error)
{
    if (isDirectory)
    {
        // 目录没有 wallpaper.json：沿用旧行为，入口固定找 index.html
        std::error_code ec;
        if (!std::filesystem::is_regular_file(target / L"index.html", ec))
        {
            error = "目录中缺少 wallpaper.json（且没有 index.html 可兼容加载）：" + PathUtf8(target);
            return false;
        }
        out.root = target;
        out.id = target.filename().empty() ? L"custom-web" : target.filename().wstring();
        out.title = out.id;
        out.type = L"web";
        out.entry = L"index.html";
        out.fromManifest = false;
        return true;
    }

    // 单个文件：按扩展名判断 web / video / image / gif
    std::wstring ext = target.extension().wstring();
    std::transform(ext.begin(), ext.end(), ext.begin(),
                   [](wchar_t c) { return static_cast<wchar_t>(towlower(c)); });
    const bool isHtml = (ext == L".html" || ext == L".htm");
    const bool isVideo = (ext == L".mp4" || ext == L".webm" || ext == L".mkv" ||
                          ext == L".mov" || ext == L".m4v" || ext == L".avi");
    const bool isImage = (ext == L".jpg" || ext == L".jpeg" || ext == L".png" ||
                          ext == L".bmp" || ext == L".tif" || ext == L".tiff");
    const bool isGif = (ext == L".gif");
    if (!isHtml && !isVideo && !isImage && !isGif)
    {
        error = "不支持的壁纸文件类型（支持 .html/.htm、.mp4/.webm/.mkv/.mov/.m4v/.avi、"
                ".jpg/.jpeg/.png/.bmp/.tif/.tiff、.gif）：" +
                PathUtf8(target);
        return false;
    }

    out.root = target.parent_path();
    out.id = target.stem().wstring();
    out.title = out.id;
    out.type = isHtml ? L"web" : isVideo ? L"video" : isGif ? L"gif" : L"image";
    // NormalizeRelativePath 只是统一分隔符/安全检查；文件名本身不含路径分隔符
    if (!NormalizeRelativePath(target.filename().wstring(), out.entry))
    {
        error = "壁纸文件名非法：" + PathUtf8(target);
        return false;
    }
    out.fromManifest = false;
    return true;
}

}  // namespace

std::filesystem::path WallpaperPackage::Resolve(const std::wstring& relative) const
{
    std::filesystem::path p(relative);
    p.make_preferred();  // 把 manifest 里的 '/' 转成 Windows 的 '\'
    return root / p;
}

bool WallpaperPackage::HasPermission(std::wstring_view permission) const
{
    return std::find(permissions.begin(), permissions.end(), permission) != permissions.end();
}

bool LoadWallpaperPackage(const std::filesystem::path& input, WallpaperPackage& out,
                          std::string& error)
{
    error.clear();
    if (input.empty())
    {
        error = "未指定壁纸包路径";
        return false;
    }

    // 1) 规范化输入路径为绝对路径（兼容相对当前工作目录的参数）
    std::error_code ec;
    std::filesystem::path target = input;
    if (target.is_relative())
    {
        const std::filesystem::path absolute = std::filesystem::absolute(target, ec);
        if (!ec)
        {
            target = absolute;
        }
        ec.clear();
    }
    const std::filesystem::path canonical = std::filesystem::weakly_canonical(target, ec);
    if (!ec)
    {
        target = canonical;
    }
    ec.clear();

    if (!std::filesystem::exists(target, ec))
    {
        error = "壁纸包路径不存在：" + PathUtf8(target);
        return false;
    }
    const bool isDirectory = std::filesystem::is_directory(target, ec);
    ec.clear();

    out = WallpaperPackage{};

    // 2) 显式指定 wallpaper.json 文件：包根目录是它所在目录（文件名比较不区分大小写）
    if (!isDirectory)
    {
        std::wstring fileName = target.filename().wstring();
        std::transform(fileName.begin(), fileName.end(), fileName.begin(),
                       [](wchar_t c) { return static_cast<wchar_t>(towlower(c)); });
        if (fileName == L"wallpaper.json")
        {
            return LoadFromManifest(target.parent_path(), target, out, error);
        }
    }

    // 3) 目录里存在 wallpaper.json：按 manifest 加载
    if (isDirectory)
    {
        const std::filesystem::path manifestPath = target / L"wallpaper.json";
        if (std::filesystem::exists(manifestPath, ec))
        {
            return LoadFromManifest(target, manifestPath, out, error);
        }
        ec.clear();
    }

    // 4) 兼容旧用法：单个 HTML/视频文件，或无 manifest 的 HTML 目录
    if (!MakeAdHocPackage(target, isDirectory, out, error))
    {
        return false;
    }
    out.root = isDirectory ? target : target.parent_path();
    return true;
}

std::filesystem::path DefaultWallpaperPackageDir()
{
    wchar_t modulePath[MAX_PATH];
    const DWORD n = GetModuleFileNameW(nullptr, modulePath, MAX_PATH);
    if (n == 0 || n >= MAX_PATH)
    {
        return {};
    }
    return std::filesystem::path(modulePath).parent_path() / L"assets" / L"default_wallpapers" /
           L"demo-video";
}

std::filesystem::path GetWallpaperOverridePath()
{
    // 命令行优先：--wallpaper <path> 或 --wallpaper=<path>
    int argc = 0;
    PWSTR* argv = CommandLineToArgvW(GetCommandLineW(), &argc);
    if (argv)
    {
        std::filesystem::path result;
        for (int i = 1; i < argc; ++i)
        {
            const std::wstring_view arg = argv[i];
            if (arg == L"--wallpaper" && i + 1 < argc)
            {
                result = argv[++i];
            }
            else if (arg.rfind(L"--wallpaper=", 0) == 0)
            {
                result = std::wstring(arg.substr(12));
            }
        }
        LocalFree(argv);
        if (!result.empty())
        {
            return result;
        }
    }

    // 其次环境变量：LWP_WALLPAPER
    wchar_t buf[32768];
    const DWORD n = GetEnvironmentVariableW(L"LWP_WALLPAPER", buf, 32768);
    if (n > 0 && n < 32768)
    {
        return std::filesystem::path(std::wstring(buf, n));
    }
    return {};
}

}  // namespace lwp::core
