// ============================================================================
//  core/property_store 实现
//
//  阅读顺序：
//    Initialize → LoadDocument / FindPackageProperties / ComputeValues / SaveDocument
//    → SetValue / PollExternalChanges
// ============================================================================

#include "core/property_store.h"

#include "common/log.h"
#include "common/text.h"

#include <windows.h>

#include <cmath>
#include <fstream>
#include <format>
#include <system_error>
#include <utility>

namespace lwp::core {
namespace {

constexpr std::streamoff kMaxSettingsBytes = 4 * 1024 * 1024;  // settings.json 上限 4 MiB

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

}  // namespace

PropertyStore::PropertyStore() = default;

PropertyStore::~PropertyStore() = default;

std::filesystem::path PropertyStore::ResolveSettingsPath()
{
    // %APPDATA%\LivaPaperCore\settings.json（每用户漫游配置目录）
    wchar_t buffer[32768];
    DWORD length = GetEnvironmentVariableW(L"APPDATA", buffer, 32768);
    std::filesystem::path dir;
    if (length > 0 && length < 32768)
    {
        dir = std::filesystem::path(std::wstring(buffer, length));
    }
    else
    {
        length = GetEnvironmentVariableW(L"USERPROFILE", buffer, 32768);
        if (length > 0 && length < 32768)
        {
            dir = std::filesystem::path(std::wstring(buffer, length)) / L"AppData" /
                  L"Roaming";
        }
        else
        {
            std::error_code ec;
            dir = std::filesystem::temp_directory_path(ec);
        }
    }
    const std::filesystem::path settingsDir = dir / L"LivaPaperCore";
    const std::filesystem::path settingsPath = settingsDir / L"settings.json";
    // 旧版本（LiveWallpaper）属性设置迁移：仅新文件不存在且旧文件存在时复制一次
    const std::filesystem::path legacyPath = dir / L"LiveWallpaper" / L"settings.json";
    std::error_code ec;
    if (!std::filesystem::exists(settingsPath, ec) &&
        std::filesystem::exists(legacyPath, ec))
    {
        std::filesystem::create_directories(settingsDir, ec);
        std::filesystem::copy_file(legacyPath, settingsPath,
                                   std::filesystem::copy_options::skip_existing, ec);
        if (!ec)
        {
            log::Info("已从旧版本迁移属性设置：{} -> {}",
                      text::WideToUtf8(legacyPath.wstring()),
                      text::WideToUtf8(settingsPath.wstring()));
        }
    }
    return settingsPath;
}

bool PropertyStore::Initialize(const std::wstring& packageId,
                               const std::vector<PropertyDefinition>& definitions,
                               std::string* error)
{
    packageId_ = packageId;
    packageIdUtf8_ = text::WideToUtf8(packageId);
    definitions_ = definitions;
    values_.clear();
    settingsPath_ = ResolveSettingsPath();
    initialized_ = true;
    hasStamp_ = false;
    lastFileExists_ = false;
    corruptWarned_ = false;

    if (definitions_.empty())
    {
        return true;  // 没有属性定义：不读写 settings.json
    }

    json::Value doc;
    const json::Value* saved = nullptr;
    if (LoadDocument(doc))
    {
        saved = FindPackageProperties(doc, packageId_);
    }
    ComputeValues(saved, values_);

    // 首次运行/尚无该包分区时写回：生成 settings.json 并包含默认值（方便手改验证）
    std::string saveError;
    if (!SaveDocument(&saveError))
    {
        if (error)
        {
            *error = saveError;
        }
    }
    return true;
}

bool PropertyStore::LoadDocument(json::Value& doc, bool quiet)
{
    doc = json::Value();
    std::error_code ec;
    if (!std::filesystem::exists(settingsPath_, ec))
    {
        doc = json::Value::MakeObject({});
        return true;  // 文件不存在视为空文档
    }

    std::ifstream file(settingsPath_, std::ios::binary);
    if (!file)
    {
        if (!quiet)
        {
            log::Warn("PropertyStore：无法打开设置文件：{}",
                      text::WideToUtf8(settingsPath_.wstring()));
        }
        return false;
    }
    file.seekg(0, std::ios::end);
    const std::streamoff size = file.tellg();
    if (size < 0 || size > kMaxSettingsBytes)
    {
        if (!quiet)
        {
            log::Warn("PropertyStore：设置文件大小异常（{} 字节）：{}", static_cast<long long>(size),
                      text::WideToUtf8(settingsPath_.wstring()));
        }
        return false;
    }
    file.seekg(0, std::ios::beg);
    std::string text(static_cast<std::size_t>(size), '\0');
    if (size > 0 && !file.read(text.data(), size))
    {
        if (!quiet)
        {
            log::Warn("PropertyStore：读取设置文件失败：{}",
                      text::WideToUtf8(settingsPath_.wstring()));
        }
        return false;
    }

    json::Value parsed;
    json::ParseError parseError;
    if (!json::Parse(text, parsed, &parseError))
    {
        if (!quiet)
        {
            log::Warn("PropertyStore：settings.json 解析失败（偏移 {}）：{}，使用默认属性值",
                      parseError.offset, parseError.message);
        }
        return false;
    }
    if (!parsed.IsObject())
    {
        if (!quiet)
        {
            log::Warn("PropertyStore：settings.json 顶层必须是对象，使用默认属性值");
        }
        return false;
    }
    doc = std::move(parsed);
    return true;
}

const json::Value* PropertyStore::FindPackageProperties(const json::Value& doc,
                                                        const std::wstring& packageId)
{
    const std::string key = text::WideToUtf8(packageId);
    const json::Value* wallpapers = doc.Find("wallpapers");
    if (!wallpapers || !wallpapers->IsObject())
    {
        return nullptr;
    }
    const json::Value* package = wallpapers->Find(key);
    if (!package || !package->IsObject())
    {
        return nullptr;
    }
    const json::Value* properties = package->Find("properties");
    return (properties && properties->IsObject()) ? properties : nullptr;
}

void PropertyStore::ComputeValues(const json::Value* saved, PropertyValues& out) const
{
    out.clear();
    for (const PropertyDefinition& def : definitions_)
    {
        json::Value value = def.defaultValue;
        if (saved)
        {
            if (const json::Value* savedValue = saved->Find(def.key))
            {
                json::Value normalized;
                std::string reason;
                if (ValidateValue(def, *savedValue, normalized, reason))
                {
                    value = std::move(normalized);
                }
                else
                {
                    log::Warn("PropertyStore：属性 \"{}\" 的保存值无效（{}），已回退默认值",
                              def.key, reason);
                }
            }
        }
        out[def.key] = std::move(value);
    }
}

bool PropertyStore::ValidateValue(const PropertyDefinition& def, const json::Value& value,
                                  json::Value& normalized, std::string& error) const
{
    if (def.type == "slider")
    {
        if (!value.IsNumber())
        {
            error = "slider 必须是数字";
            return false;
        }
        const double number = value.NumberValue();
        if (!std::isfinite(number) || number < def.min || number > def.max)
        {
            error = std::format("slider 超出范围 [{}, {}]", def.min, def.max);
            return false;
        }
        normalized = json::Value::MakeNumber(number);
        return true;
    }
    if (def.type == "checkbox")
    {
        if (!value.IsBool())
        {
            error = "checkbox 必须是布尔值";
            return false;
        }
        normalized = value;
        return true;
    }
    if (def.type == "color")
    {
        if (!value.IsString() || !IsHexColor(value.StringValue()))
        {
            error = "color 必须是 #RRGGBB 字符串";
            return false;
        }
        normalized = value;
        return true;
    }
    if (def.type == "dropdown")
    {
        if (!value.IsString())
        {
            error = "dropdown 必须是字符串";
            return false;
        }
        bool found = false;
        for (const auto& option : def.options)
        {
            if (option.first == value.StringValue())
            {
                found = true;
                break;
            }
        }
        if (!found)
        {
            error = "dropdown 的值不在 options 中";
            return false;
        }
        normalized = value;
        return true;
    }
    if (def.type == "text" || def.type == "file")
    {
        if (!value.IsString())
        {
            error = def.type + " 必须是字符串";
            return false;
        }
        normalized = value;
        return true;
    }
    error = "未知的属性类型：" + def.type;
    return false;
}

bool PropertyStore::SaveDocument(std::string* error)
{
    if (definitions_.empty())
    {
        return true;
    }

    // 读取现有文档（保留其他壁纸与未知字段）；损坏/不存在则从空文档开始
    json::Value doc;
    if (!LoadDocument(doc, true) || !doc.IsObject())
    {
        doc = json::Value::MakeObject({});
    }
    doc.Set("version", json::Value::MakeNumber(1));

    json::Value wallpapers = json::Value::MakeObject({});
    if (const json::Value* existing = doc.Find("wallpapers");
        existing && existing->IsObject())
    {
        wallpapers = *existing;
    }
    json::Value package = json::Value::MakeObject({});
    if (const json::Value* existingPackage = wallpapers.Find(packageIdUtf8_);
        existingPackage && existingPackage->IsObject())
    {
        package = *existingPackage;
    }
    json::Value properties = json::Value::MakeObject({});
    for (const auto& [key, value] : values_)
    {
        properties.Set(key, value);
    }
    package.Set("properties", properties);
    wallpapers.Set(packageIdUtf8_, package);
    doc.Set("wallpapers", wallpapers);

    const std::string text = json::Serialize(doc);

    std::error_code ec;
    if (!settingsPath_.parent_path().empty())
    {
        std::filesystem::create_directories(settingsPath_.parent_path(), ec);
        if (ec)
        {
            if (error)
            {
                *error = "创建配置目录失败：" +
                         text::WideToUtf8(settingsPath_.parent_path().wstring());
            }
            return false;
        }
    }

    // 原子写：临时文件写完后再替换目标文件
    std::filesystem::path tempPath = settingsPath_;
    tempPath += L".tmp";
    {
        std::ofstream out(tempPath, std::ios::binary | std::ios::trunc);
        if (!out)
        {
            if (error)
            {
                *error = "无法写入临时设置文件：" + text::WideToUtf8(tempPath.wstring());
            }
            return false;
        }
        out.write(text.data(), static_cast<std::streamsize>(text.size()));
        if (!out.good())
        {
            if (error)
            {
                *error = "写入设置文件失败：" + text::WideToUtf8(tempPath.wstring());
            }
            out.close();
            std::filesystem::remove(tempPath, ec);
            return false;
        }
    }
    if (!MoveFileExW(tempPath.c_str(), settingsPath_.c_str(),
                     MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH))
    {
        std::error_code renameError;
        std::filesystem::rename(tempPath, settingsPath_, renameError);
        if (renameError)
        {
            if (error)
            {
                *error = "替换设置文件失败：" + text::WideToUtf8(settingsPath_.wstring());
            }
            std::filesystem::remove(tempPath, ec);
            return false;
        }
    }
    UpdateStamp();
    return true;
}

void PropertyStore::UpdateStamp()
{
    std::error_code ec;
    hasStamp_ = true;
    lastFileExists_ = std::filesystem::exists(settingsPath_, ec);
    if (!lastFileExists_)
    {
        lastFileSize_ = 0;
        return;
    }
    const auto writeTime = std::filesystem::last_write_time(settingsPath_, ec);
    if (!ec)
    {
        lastWriteTime_ = writeTime;
    }
    ec.clear();
    const auto size = std::filesystem::file_size(settingsPath_, ec);
    lastFileSize_ = ec ? 0 : size;
}

bool PropertyStore::SetValue(const std::string& key, const json::Value& value, bool& changed,
                             std::string& error)
{
    changed = false;
    error.clear();
    if (!initialized_)
    {
        error = "PropertyStore 尚未初始化";
        return false;
    }
    const PropertyDefinition* def = nullptr;
    for (const PropertyDefinition& candidate : definitions_)
    {
        if (candidate.key == key)
        {
            def = &candidate;
            break;
        }
    }
    if (!def)
    {
        error = "未定义的属性：" + key;
        return false;
    }
    json::Value normalized;
    if (!ValidateValue(*def, value, normalized, error))
    {
        error = "属性 \"" + key + "\" 的值无效：" + error;
        return false;
    }
    const auto it = values_.find(key);
    if (it != values_.end() && it->second == normalized)
    {
        return true;  // 值未变化
    }
    values_[key] = std::move(normalized);
    changed = true;
    if (!SaveDocument(&error))
    {
        return false;
    }
    return true;
}

bool PropertyStore::PollExternalChanges()
{
    if (!initialized_ || definitions_.empty())
    {
        return false;
    }
    std::error_code ec;
    const bool exists = std::filesystem::exists(settingsPath_, ec);
    if (ec || !exists)
    {
        return false;  // 文件被删除：保持当前值（下次保存会重建）
    }
    const auto writeTime = std::filesystem::last_write_time(settingsPath_, ec);
    if (ec)
    {
        return false;
    }
    ec.clear();
    const auto size = std::filesystem::file_size(settingsPath_, ec);
    if (ec)
    {
        return false;
    }
    if (hasStamp_ && lastFileExists_ && writeTime == lastWriteTime_ && size == lastFileSize_)
    {
        return false;  // 文件没有变化
    }

    // 文件被外部修改（可能正写到一半）：解析失败时不更新 stamp，下一轮重试；告警只记一次
    json::Value doc;
    if (!LoadDocument(doc, corruptWarned_))
    {
        corruptWarned_ = true;
        return false;
    }
    corruptWarned_ = false;
    hasStamp_ = true;
    lastFileExists_ = true;
    lastWriteTime_ = writeTime;
    lastFileSize_ = size;

    const json::Value* saved = FindPackageProperties(doc, packageId_);
    PropertyValues next;
    ComputeValues(saved, next);
    if (next == values_)
    {
        return false;
    }
    values_ = std::move(next);
    return true;
}

std::string PropertyStore::DescribeValues(const PropertyValues& values)
{
    std::string out;
    for (const auto& [key, value] : values)
    {
        if (!out.empty())
        {
            out.push_back(',');
        }
        out += key;
        out.push_back('=');
        out += json::Serialize(value);
    }
    return out;
}

}  // namespace lwp::core
