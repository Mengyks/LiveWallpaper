// ============================================================================
//  common/json —— 最小 JSON 解析器（只解析，不负责序列化）
//
//  为什么自己写一个小解析器：
//    - Step 1 需要解析壁纸包 wallpaper.json（嵌套对象/数组/字符串/数字/布尔）；
//    - mpv IPC 的回复和事件也是逐行 JSON，可以直接复用同一个解析器；
//    - 不引入第三方依赖，源码完全可控（体积小、无额外构建步骤）。
//  限制（刻意保持简单）：
//    - 对象用 vector<pair<string, Value>> 保存，保留原始字段顺序；
//    - 查找字段是线性扫描（manifest / IPC 对象都很小）；
//    - 数字统一存 double，整数用 IntValue() 取整（只接受整数值的 number）；
//    - 最大嵌套深度 64 层，防止恶意输入导致栈溢出。
//
//  用法：
//    json::Value root;
//    json::ParseError err;
//    if (!json::Parse(text, root, &err)) { ... err.offset / err.message ... }
//    const json::Value* type = root.Find("type");
//    if (type && type->IsString()) { ... type->StringValue() ... }
// ============================================================================

#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace lwp::json {

// JSON 值：Null / Bool / Number / String / Array / Object 六种类型
class Value
{
public:
    enum class Type
    {
        Null,
        Bool,
        Number,
        String,
        Array,
        Object
    };

    using Array = std::vector<Value>;
    using Object = std::vector<std::pair<std::string, Value>>;  // 保留字段顺序

    Value() = default;

    static Value MakeBool(bool v);
    static Value MakeNumber(double v);
    static Value MakeString(std::string v);
    static Value MakeArray(Array v);
    static Value MakeObject(Object v);

    Type GetType() const { return type_; }
    bool IsNull() const { return type_ == Type::Null; }
    bool IsBool() const { return type_ == Type::Bool; }
    bool IsNumber() const { return type_ == Type::Number; }
    bool IsString() const { return type_ == Type::String; }
    bool IsArray() const { return type_ == Type::Array; }
    bool IsObject() const { return type_ == Type::Object; }

    // 以下访问器在类型不匹配时返回 fallback / 空容器（不会抛异常）
    bool BoolValue(bool fallback = false) const;
    double NumberValue(double fallback = 0.0) const;
    // 仅当数字是整数值时返回它；否则返回 fallback
    std::int64_t IntValue(std::int64_t fallback = 0) const;
    const std::string& StringValue() const;
    const Array& ArrayValue() const;
    const Object& ObjectValue() const;

    // 在对象里按 key 查找字段；不存在或不是对象时返回 nullptr
    const Value* Find(std::string_view key) const;

    // 修改对象/数组（便于构造协议消息与合并设置）：
    //   Set ：对象中插入或替换字段（当前为 Null 时自动转为 Object；非对象忽略）
    //   Push：数组末尾追加元素（当前为 Null 时自动转为 Array；非数组忽略）
    void Set(std::string key, Value value);
    void Push(Value value);

    // 相等比较（递归比较类型与内容；用于属性值变化判断、map 比较）
    bool operator==(const Value& other) const;
    bool operator!=(const Value& other) const { return !(*this == other); }

private:
    Type type_ = Type::Null;
    bool bool_ = false;
    double number_ = 0.0;
    std::string string_;
    Array array_;
    Object object_;
};

// 解析错误位置（字节偏移）与中文描述
struct ParseError
{
    std::size_t offset = 0;
    std::string message;
};

// 解析 UTF-8 JSON 文本：
//   - 允许开头有 UTF-8 BOM（EF BB BF）与首尾空白；
//   - 解析完成后只允许剩余空白，尾随内容视为错误；
//   - 成功返回 true 并写入 out；失败返回 false（out 不变）并填写 error（若提供）。
bool Parse(std::string_view text, Value& out, ParseError* error = nullptr);

// 序列化为紧凑 UTF-8 JSON 文本（对象保持插入顺序；字符串转义引号/反斜杠/控制字符，
// 非 ASCII 的 UTF-8 字节原样输出；非有限数字输出 null）。
std::string Serialize(const Value& value);

}  // namespace lwp::json
