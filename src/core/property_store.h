// ============================================================================
//  core/property_store —— 壁纸属性值存储（Step 3）
//
//  数据流：
//    wallpaper.json 的 properties（属性定义，WallpaperPackage 解析/校验）
//      → PropertyStore 计算当前值（已保存值，若无/非法则用默认值）
//      → 持久化到 %APPDATA%\LivaPaperCore\settings.json：
//          {
//            "version": 1,
//            "wallpapers": {
//              "<包 id>": { "properties": { "key": value, ... } }
//            }
//          }
//      → App 调 Player::OnPropertiesChanged → WebPlayer 发送协议 v2 properties 事件
//
//  值变更来源（暂不做设置 UI）：
//    1) SetValue()：代码修改（供未来设置界面）；
//    2) 手改 settings.json：App 看门狗每 500ms 调 PollExternalChanges()，
//       检测文件 mtime/大小变化后重载当前包的值（解析失败/写一半时不覆盖、不刷屏，下一轮重试）。
//  写回时保留 settings.json 里其他壁纸与未知字段；采用临时文件 + MoveFileEx 替换的原子写。
// ============================================================================

#pragma once

#include "core/host_state.h"
#include "core/wallpaper_package.h"

#include <cstdint>
#include <filesystem>
#include <string>
#include <vector>

namespace lwp::core {

class PropertyStore
{
public:
    PropertyStore();
    ~PropertyStore();

    PropertyStore(const PropertyStore&) = delete;
    PropertyStore& operator=(const PropertyStore&) = delete;

    // 初始化：加载 settings.json（不存在/损坏则用默认值），并把合并后的当前值写回文件
    // （首次运行即生成 settings.json，便于手改验证）。
    // packageId 用于在 settings.json 中分区；definitions 为空时不做文件读写。
    // 值/corrupt 等问题通过日志与 error 输出；返回值仅表示初始化流程完成。
    bool Initialize(const std::wstring& packageId,
                    const std::vector<PropertyDefinition>& definitions,
                    std::string* error = nullptr);

    // 当前生效值（包含默认值）；无属性定义时为空
    const PropertyValues& Values() const { return values_; }
    bool HasDefinitions() const { return !definitions_.empty(); }
    const std::filesystem::path& SettingsPath() const { return settingsPath_; }

    // 设置单个属性值（校验类型/范围后更新并持久化）。
    // changed 表示值是否真的变化；失败返回 false 并填写 error（未定义的键/值非法/写入失败）。
    bool SetValue(const std::string& key, const json::Value& value, bool& changed,
                  std::string& error);

    // 周期调用（App 看门狗 500ms）：检测 settings.json 被外部修改并重载当前包的值。
    // 返回 true 表示当前值发生了变化，调用方应通知播放器发送 properties 事件。
    bool PollExternalChanges();

    // 把一组值格式化成简短文本（如 gain=1,color="#ffaa00"），用于日志
    static std::string DescribeValues(const PropertyValues& values);

private:
    static std::filesystem::path ResolveSettingsPath();
    // 读取整个 settings.json 文档；文件不存在视为空文档（返回 true）
    bool LoadDocument(json::Value& doc, bool quiet = false);
    // 把当前包的值合并写回 settings.json（保留其他包/字段）
    bool SaveDocument(std::string* error);
    // 从文档里找到当前包的 properties 对象（不存在返回 nullptr）
    static const json::Value* FindPackageProperties(const json::Value& doc,
                                                    const std::wstring& packageId);
    // 校验并规范化一个属性值（按定义的类型/范围）
    bool ValidateValue(const PropertyDefinition& def, const json::Value& value,
                       json::Value& normalized, std::string& error) const;
    // 根据定义 + 已保存值计算当前值（缺失/非法回退默认值）
    void ComputeValues(const json::Value* saved, PropertyValues& out) const;
    // 记录 settings.json 当前的修改时间与大小（用于外部修改检测）
    void UpdateStamp();

    std::wstring packageId_;
    std::string packageIdUtf8_;
    std::vector<PropertyDefinition> definitions_;
    PropertyValues values_;
    std::filesystem::path settingsPath_;
    bool initialized_ = false;

    // 外部修改检测缓存
    bool hasStamp_ = false;
    bool lastFileExists_ = false;
    std::filesystem::file_time_type lastWriteTime_{};
    std::uintmax_t lastFileSize_ = 0;
    bool corruptWarned_ = false;  // 文件损坏/写一半时只告警一次
};

}  // namespace lwp::core
