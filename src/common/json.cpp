// ============================================================================
//  common/json 实现 —— 递归下降解析器
//
//  阅读顺序：
//    Parse() → Parser::ParseValue() 分派到 ParseObject/ParseArray/ParseString/ParseNumber...
//    每个函数成功时推进 pos_，失败时通过 Fail() 记录第一个错误的偏移和描述。
// ============================================================================

#include "common/json.h"

#include <cerrno>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <format>
#include <limits>

namespace lwp::json {
namespace {

constexpr int kMaxDepth = 64;  // 最大嵌套深度（防止恶意输入导致递归栈溢出）

// 空值占位：访问器类型不匹配时返回空串/空容器
const std::string kEmptyString;
const Value::Array kEmptyArray;
const Value::Object kEmptyObject;

class Parser
{
public:
    explicit Parser(std::string_view text) : text_(text) {}

    bool ParseDocument(Value& out, ParseError* error)
    {
        // 跳过 UTF-8 BOM（有些编辑器保存 JSON 时会带 BOM）
        if (text_.size() >= 3 && static_cast<unsigned char>(text_[0]) == 0xEF &&
            static_cast<unsigned char>(text_[1]) == 0xBB &&
            static_cast<unsigned char>(text_[2]) == 0xBF)
        {
            pos_ = 3;
        }
        SkipWhitespace();
        if (!ParseValue(out, 0))
        {
            if (error)
            {
                *error = {failOffset_, failMessage_};
            }
            return false;
        }
        SkipWhitespace();
        if (!AtEnd())
        {
            Fail("JSON 末尾存在多余内容");
            if (error)
            {
                *error = {failOffset_, failMessage_};
            }
            return false;
        }
        return true;
    }

private:
    bool AtEnd() const { return pos_ >= text_.size(); }
    char Peek() const { return AtEnd() ? '\0' : text_[pos_]; }

    void SkipWhitespace()
    {
        while (!AtEnd())
        {
            const char c = text_[pos_];
            if (c == ' ' || c == '\t' || c == '\r' || c == '\n')
            {
                ++pos_;
            }
            else
            {
                break;
            }
        }
    }

    // 记录第一个错误（后续错误不覆盖），返回 false 方便 return Fail(...)
    bool Fail(std::string message)
    {
        if (failOffset_ == std::numeric_limits<std::size_t>::max())
        {
            failOffset_ = pos_;
            failMessage_ = std::move(message);
        }
        return false;
    }

    bool ParseValue(Value& out, int depth)
    {
        if (depth > kMaxDepth)
        {
            return Fail("JSON 嵌套过深");
        }
        SkipWhitespace();
        if (AtEnd())
        {
            return Fail("JSON 意外结束");
        }
        const char c = Peek();
        switch (c)
        {
        case '{':
            return ParseObject(out, depth);
        case '[':
            return ParseArray(out, depth);
        case '"':
        {
            std::string s;
            if (!ParseString(s))
            {
                return false;
            }
            out = Value::MakeString(std::move(s));
            return true;
        }
        case 't':
            return ParseLiteral("true", Value::MakeBool(true), out);
        case 'f':
            return ParseLiteral("false", Value::MakeBool(false), out);
        case 'n':
            return ParseLiteral("null", Value(), out);
        default:
            if (c == '-' || (c >= '0' && c <= '9'))
            {
                return ParseNumber(out);
            }
            return Fail(std::format("JSON 非法字符 '{}'", c));
        }
    }

    bool ParseLiteral(std::string_view literal, Value value, Value& out)
    {
        if (text_.substr(pos_, literal.size()) != literal)
        {
            return Fail("JSON 字面量非法");
        }
        pos_ += literal.size();
        out = std::move(value);
        return true;
    }

    bool ParseObject(Value& out, int depth)
    {
        ++pos_;  // '{'
        Value::Object object;
        SkipWhitespace();
        if (Peek() == '}')
        {
            ++pos_;
            out = Value::MakeObject(std::move(object));
            return true;
        }
        while (true)
        {
            SkipWhitespace();
            if (Peek() != '"')
            {
                return Fail("JSON 对象的键必须是字符串");
            }
            std::string key;
            if (!ParseString(key))
            {
                return false;
            }
            SkipWhitespace();
            if (Peek() != ':')
            {
                return Fail("JSON 对象缺少 ':'");
            }
            ++pos_;
            Value value;
            if (!ParseValue(value, depth + 1))
            {
                return false;
            }
            object.emplace_back(std::move(key), std::move(value));
            SkipWhitespace();
            if (Peek() == ',')
            {
                ++pos_;
                continue;
            }
            if (Peek() == '}')
            {
                ++pos_;
                out = Value::MakeObject(std::move(object));
                return true;
            }
            return Fail("JSON 对象缺少 ',' 或 '}'");
        }
    }

    bool ParseArray(Value& out, int depth)
    {
        ++pos_;  // '['
        Value::Array array;
        SkipWhitespace();
        if (Peek() == ']')
        {
            ++pos_;
            out = Value::MakeArray(std::move(array));
            return true;
        }
        while (true)
        {
            Value value;
            if (!ParseValue(value, depth + 1))
            {
                return false;
            }
            array.push_back(std::move(value));
            SkipWhitespace();
            if (Peek() == ',')
            {
                ++pos_;
                continue;
            }
            if (Peek() == ']')
            {
                ++pos_;
                out = Value::MakeArray(std::move(array));
                return true;
            }
            return Fail("JSON 数组缺少 ',' 或 ']'");
        }
    }

    // 解析字符串（pos_ 指向开头的 '"'）。支持 \\ \" \/ \b \f \n \r \t \uXXXX（含代理对）。
    bool ParseString(std::string& out)
    {
        ++pos_;  // '"'
        out.clear();
        while (!AtEnd())
        {
            const unsigned char c = static_cast<unsigned char>(text_[pos_++]);
            if (c == '"')
            {
                return true;
            }
            if (c < 0x20)
            {
                return Fail("JSON 字符串包含未转义的控制字符");
            }
            if (c != '\\')
            {
                out.push_back(static_cast<char>(c));  // 普通字节（含 UTF-8 多字节序列）
                continue;
            }
            // 转义序列
            if (AtEnd())
            {
                return Fail("JSON 字符串转义不完整");
            }
            const char esc = text_[pos_++];
            switch (esc)
            {
            case '"': out.push_back('"'); break;
            case '\\': out.push_back('\\'); break;
            case '/': out.push_back('/'); break;
            case 'b': out.push_back('\b'); break;
            case 'f': out.push_back('\f'); break;
            case 'n': out.push_back('\n'); break;
            case 'r': out.push_back('\r'); break;
            case 't': out.push_back('\t'); break;
            case 'u':
            {
                std::uint32_t codePoint = 0;
                if (!ParseHex4(codePoint))
                {
                    return false;
                }
                // UTF-16 代理对：高代理后必须紧跟 \uXXXX 低代理
                if (codePoint >= 0xD800 && codePoint <= 0xDBFF)
                {
                    if (pos_ + 1 >= text_.size() || text_[pos_] != '\\' || text_[pos_ + 1] != 'u')
                    {
                        return Fail("JSON 字符串的 Unicode 高代理缺少低代理");
                    }
                    pos_ += 2;
                    std::uint32_t low = 0;
                    if (!ParseHex4(low))
                    {
                        return false;
                    }
                    if (low < 0xDC00 || low > 0xDFFF)
                    {
                        return Fail("JSON 字符串的 Unicode 代理对非法");
                    }
                    codePoint = 0x10000 + ((codePoint - 0xD800) << 10) + (low - 0xDC00);
                }
                else if (codePoint >= 0xDC00 && codePoint <= 0xDFFF)
                {
                    return Fail("JSON 字符串出现孤立的 Unicode 低代理");
                }
                AppendUtf8(out, codePoint);
                break;
            }
            default:
                return Fail("JSON 字符串包含未知转义");
            }
        }
        return Fail("JSON 字符串没有结束引号");
    }

    bool ParseHex4(std::uint32_t& out)
    {
        if (pos_ + 4 > text_.size())
        {
            return Fail("JSON 的 \\u 转义长度不足");
        }
        std::uint32_t value = 0;
        for (int i = 0; i < 4; ++i)
        {
            const char c = text_[pos_++];
            value <<= 4;
            if (c >= '0' && c <= '9')
            {
                value |= static_cast<std::uint32_t>(c - '0');
            }
            else if (c >= 'a' && c <= 'f')
            {
                value |= static_cast<std::uint32_t>(c - 'a' + 10);
            }
            else if (c >= 'A' && c <= 'F')
            {
                value |= static_cast<std::uint32_t>(c - 'A' + 10);
            }
            else
            {
                return Fail("JSON 的 \\u 转义包含非十六进制字符");
            }
        }
        out = value;
        return true;
    }

    static void AppendUtf8(std::string& out, std::uint32_t cp)
    {
        if (cp <= 0x7F)
        {
            out.push_back(static_cast<char>(cp));
        }
        else if (cp <= 0x7FF)
        {
            out.push_back(static_cast<char>(0xC0 | (cp >> 6)));
            out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
        }
        else if (cp <= 0xFFFF)
        {
            out.push_back(static_cast<char>(0xE0 | (cp >> 12)));
            out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
            out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
        }
        else
        {
            out.push_back(static_cast<char>(0xF0 | (cp >> 18)));
            out.push_back(static_cast<char>(0x80 | ((cp >> 12) & 0x3F)));
            out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
            out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
        }
    }

    // 解析 JSON 数字（语法严格；用 strtod 转 double）
    bool ParseNumber(Value& out)
    {
        const std::size_t start = pos_;
        if (Peek() == '-')
        {
            ++pos_;
        }
        if (AtEnd())
        {
            return Fail("JSON 数字不完整");
        }
        if (Peek() == '0')
        {
            ++pos_;  // 前导 0 后不能直接跟数字
            if (Peek() >= '0' && Peek() <= '9')
            {
                return Fail("JSON 数字不允许前导 0");
            }
        }
        else if (Peek() >= '1' && Peek() <= '9')
        {
            while (Peek() >= '0' && Peek() <= '9')
            {
                ++pos_;
            }
        }
        else
        {
            return Fail("JSON 数字格式非法");
        }
        if (Peek() == '.')
        {
            ++pos_;
            if (!(Peek() >= '0' && Peek() <= '9'))
            {
                return Fail("JSON 数字小数点后缺少数字");
            }
            while (Peek() >= '0' && Peek() <= '9')
            {
                ++pos_;
            }
        }
        if (Peek() == 'e' || Peek() == 'E')
        {
            ++pos_;
            if (Peek() == '+' || Peek() == '-')
            {
                ++pos_;
            }
            if (!(Peek() >= '0' && Peek() <= '9'))
            {
                return Fail("JSON 数字指数部分缺少数字");
            }
            while (Peek() >= '0' && Peek() <= '9')
            {
                ++pos_;
            }
        }

        const std::string token(text_.substr(start, pos_ - start));
        errno = 0;
        char* endPtr = nullptr;
        const double value = std::strtod(token.c_str(), &endPtr);
        if (errno == ERANGE || !std::isfinite(value) || endPtr != token.c_str() + token.size())
        {
            return Fail("JSON 数字超出可表示范围");
        }
        out = Value::MakeNumber(value);
        return true;
    }

    std::string_view text_;
    std::size_t pos_ = 0;
    std::size_t failOffset_ = std::numeric_limits<std::size_t>::max();
    std::string failMessage_;
};

}  // namespace

Value Value::MakeBool(bool v)
{
    Value value;
    value.type_ = Type::Bool;
    value.bool_ = v;
    return value;
}

Value Value::MakeNumber(double v)
{
    Value value;
    value.type_ = Type::Number;
    value.number_ = v;
    return value;
}

Value Value::MakeString(std::string v)
{
    Value value;
    value.type_ = Type::String;
    value.string_ = std::move(v);
    return value;
}

Value Value::MakeArray(Array v)
{
    Value value;
    value.type_ = Type::Array;
    value.array_ = std::move(v);
    return value;
}

Value Value::MakeObject(Object v)
{
    Value value;
    value.type_ = Type::Object;
    value.object_ = std::move(v);
    return value;
}

bool Value::BoolValue(bool fallback) const
{
    return type_ == Type::Bool ? bool_ : fallback;
}

double Value::NumberValue(double fallback) const
{
    return type_ == Type::Number ? number_ : fallback;
}

std::int64_t Value::IntValue(std::int64_t fallback) const
{
    if (type_ != Type::Number)
    {
        return fallback;
    }
    // 只接受整数值的 number，且在 int64 安全范围内
    if (std::floor(number_) != number_)
    {
        return fallback;
    }
    if (number_ < static_cast<double>(std::numeric_limits<std::int64_t>::min()) ||
        number_ > static_cast<double>(std::numeric_limits<std::int64_t>::max()))
    {
        return fallback;
    }
    return static_cast<std::int64_t>(number_);
}

const std::string& Value::StringValue() const
{
    return type_ == Type::String ? string_ : kEmptyString;
}

const Value::Array& Value::ArrayValue() const
{
    return type_ == Type::Array ? array_ : kEmptyArray;
}

const Value::Object& Value::ObjectValue() const
{
    return type_ == Type::Object ? object_ : kEmptyObject;
}

const Value* Value::Find(std::string_view key) const
{
    if (type_ != Type::Object)
    {
        return nullptr;
    }
    for (const auto& [k, v] : object_)
    {
        if (k == key)
        {
            return &v;
        }
    }
    return nullptr;
}

void Value::Set(std::string key, Value value)
{
    if (type_ == Type::Null)
    {
        type_ = Type::Object;
        object_.clear();
    }
    if (type_ != Type::Object)
    {
        return;
    }
    for (auto& [existingKey, existingValue] : object_)
    {
        if (existingKey == key)
        {
            existingValue = std::move(value);
            return;
        }
    }
    object_.emplace_back(std::move(key), std::move(value));
}

void Value::Push(Value value)
{
    if (type_ == Type::Null)
    {
        type_ = Type::Array;
        array_.clear();
    }
    if (type_ != Type::Array)
    {
        return;
    }
    array_.push_back(std::move(value));
}

bool Value::operator==(const Value& other) const
{
    if (type_ != other.type_)
    {
        return false;
    }
    switch (type_)
    {
    case Type::Null:
        return true;
    case Type::Bool:
        return bool_ == other.bool_;
    case Type::Number:
        return number_ == other.number_;
    case Type::String:
        return string_ == other.string_;
    case Type::Array:
        return array_ == other.array_;  // 递归使用 Value::operator==
    case Type::Object:
        return object_ == other.object_;  // pair<string, Value> 逐项递归比较
    }
    return false;
}

namespace {

// 字符串转义并加引号（UTF-8 字节原样输出，仅转义 JSON 要求转义的字符）
void SerializeString(std::string_view text, std::string& out)
{
    out.push_back('"');
    for (const unsigned char c : text)
    {
        switch (c)
        {
        case '"': out += "\\\""; break;
        case '\\': out += "\\\\"; break;
        case '\b': out += "\\b"; break;
        case '\f': out += "\\f"; break;
        case '\n': out += "\\n"; break;
        case '\r': out += "\\r"; break;
        case '\t': out += "\\t"; break;
        default:
            if (c < 0x20)
            {
                char buf[8];
                std::snprintf(buf, sizeof(buf), "\\u%04X", static_cast<unsigned>(c));
                out += buf;
            }
            else
            {
                out.push_back(static_cast<char>(c));
            }
            break;
        }
    }
    out.push_back('"');
}

void SerializeValue(const Value& value, std::string& out)
{
    switch (value.GetType())
    {
    case Value::Type::Null:
        out += "null";
        break;
    case Value::Type::Bool:
        out += value.BoolValue() ? "true" : "false";
        break;
    case Value::Type::Number:
    {
        const double number = value.NumberValue();
        if (!std::isfinite(number))
        {
            out += "null";
            break;
        }
        char buf[40];
        // 整数值输出成不带小数点的整数，其余用紧凑的 10 位有效精度
        if (std::floor(number) == number && std::fabs(number) < 9.0e15)
        {
            std::snprintf(buf, sizeof(buf), "%.0f", number);
        }
        else
        {
            std::snprintf(buf, sizeof(buf), "%.10g", number);
        }
        out += buf;
        break;
    }
    case Value::Type::String:
        SerializeString(value.StringValue(), out);
        break;
    case Value::Type::Array:
    {
        out.push_back('[');
        bool first = true;
        for (const Value& item : value.ArrayValue())
        {
            if (!first)
            {
                out.push_back(',');
            }
            first = false;
            SerializeValue(item, out);
        }
        out.push_back(']');
        break;
    }
    case Value::Type::Object:
    {
        out.push_back('{');
        bool first = true;
        for (const auto& [key, item] : value.ObjectValue())
        {
            if (!first)
            {
                out.push_back(',');
            }
            first = false;
            SerializeString(key, out);
            out.push_back(':');
            SerializeValue(item, out);
        }
        out.push_back('}');
        break;
    }
    }
}

}  // namespace

bool Parse(std::string_view text, Value& out, ParseError* error)
{
    Parser parser(text);
    return parser.ParseDocument(out, error);
}

std::string Serialize(const Value& value)
{
    std::string out;
    out.reserve(256);
    SerializeValue(value, out);
    return out;
}

}  // namespace lwp::json
