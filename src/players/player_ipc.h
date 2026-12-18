// ============================================================================
//  players/player_ipc —— 核心与播放器子进程（--player-host）之间的 JSON 序列化
//
//  核心（RemotePlayer）与 PlayerHost 子进程通过 stdin/stdout JSON 行通信；
//  本文件集中放置共享数据结构的互转函数，保证两端字段名一致、可读且易于扩展。
//  所有函数都是纯函数（无 Windows API 状态），只做值转换。
// ============================================================================

#pragma once

#include "common/json.h"
#include "common/text.h"
#include "core/host_state.h"
#include "core/wallpaper_package.h"
#include "players/player.h"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <string>
#include <string_view>
#include <utility>

namespace lwp::players::ipc {

// ---- 壁纸包（start 命令携带）----
inline json::Value PackageToJson(const core::WallpaperPackage& package)
{
    using json::Value;
    Value doc = Value::MakeObject({});
    doc.Set("root", Value::MakeString(text::WideToUtf8(package.root.wstring())));
    doc.Set("id", Value::MakeString(text::WideToUtf8(package.id)));
    doc.Set("title", Value::MakeString(text::WideToUtf8(package.title)));
    doc.Set("type", Value::MakeString(text::WideToUtf8(package.type)));
    doc.Set("entry", Value::MakeString(text::WideToUtf8(package.entry)));
    Value permissions = Value::MakeArray({});
    for (const std::wstring& permission : package.permissions)
    {
        permissions.Push(Value::MakeString(text::WideToUtf8(permission)));
    }
    doc.Set("permissions", std::move(permissions));

    Value video = Value::MakeObject({});
    video.Set("loop", Value::MakeBool(package.video.loop));
    video.Set("muted", Value::MakeBool(package.video.muted));
    video.Set("hwdec", Value::MakeString(text::WideToUtf8(package.video.hwdec)));
    Value extraArgs = Value::MakeArray({});
    for (const std::wstring& arg : package.video.extraArgs)
    {
        extraArgs.Push(Value::MakeString(text::WideToUtf8(arg)));
    }
    video.Set("mpvArgs", std::move(extraArgs));
    doc.Set("video", std::move(video));
    return doc;
}

inline bool PackageFromJson(const json::Value& doc, core::WallpaperPackage& out)
{
    if (!doc.IsObject())
    {
        return false;
    }
    const json::Value* root = doc.Find("root");
    const json::Value* type = doc.Find("type");
    const json::Value* entry = doc.Find("entry");
    if (!root || !root->IsString() || !type || !type->IsString() || !entry ||
        !entry->IsString() || root->StringValue().empty() || entry->StringValue().empty())
    {
        return false;
    }
    core::WallpaperPackage package;
    package.root = std::filesystem::path(text::Utf8ToWide(root->StringValue()));
    package.type = text::Utf8ToWide(type->StringValue());
    package.entry = text::Utf8ToWide(entry->StringValue());
    if (const json::Value* id = doc.Find("id"); id && id->IsString())
    {
        package.id = text::Utf8ToWide(id->StringValue());
    }
    if (const json::Value* title = doc.Find("title"); title && title->IsString())
    {
        package.title = text::Utf8ToWide(title->StringValue());
    }
    if (const json::Value* permissions = doc.Find("permissions");
        permissions && permissions->IsArray())
    {
        for (const json::Value& item : permissions->ArrayValue())
        {
            if (item.IsString())
            {
                package.permissions.push_back(text::Utf8ToWide(item.StringValue()));
            }
        }
    }
    if (const json::Value* video = doc.Find("video"); video && video->IsObject())
    {
        if (const json::Value* loop = video->Find("loop"); loop && loop->IsBool())
        {
            package.video.loop = loop->BoolValue();
        }
        if (const json::Value* muted = video->Find("muted"); muted && muted->IsBool())
        {
            package.video.muted = muted->BoolValue();
        }
        if (const json::Value* hwdec = video->Find("hwdec");
            hwdec && hwdec->IsString() && !hwdec->StringValue().empty())
        {
            package.video.hwdec = text::Utf8ToWide(hwdec->StringValue());
        }
        if (const json::Value* mpvArgs = video->Find("mpvArgs");
            mpvArgs && mpvArgs->IsArray())
        {
            for (const json::Value& arg : mpvArgs->ArrayValue())
            {
                if (arg.IsString())
                {
                    package.video.extraArgs.push_back(text::Utf8ToWide(arg.StringValue()));
                }
            }
        }
    }
    out = std::move(package);
    return true;
}

// ---- 输入事件（onInput 命令携带）----
inline const char* InputTypeName(InputEvent::Type type)
{
    switch (type)
    {
    case InputEvent::Type::MouseMove: return "move";
    case InputEvent::Type::MouseDown: return "down";
    case InputEvent::Type::MouseUp: return "up";
    case InputEvent::Type::Wheel: return "wheel";
    case InputEvent::Type::KeyDown: return "keyDown";
    case InputEvent::Type::KeyUp: return "keyUp";
    case InputEvent::Type::Leave: return "leave";
    }
    return "move";
}

inline json::Value InputEventToJson(const InputEvent& event)
{
    using json::Value;
    Value doc = Value::MakeObject({});
    doc.Set("kind", Value::MakeString(InputTypeName(event.type)));
    doc.Set("display", Value::MakeNumber(static_cast<double>(event.displayIndex)));
    doc.Set("button", Value::MakeNumber(event.button));
    doc.Set("wheelDelta", Value::MakeNumber(event.wheelDelta));
    doc.Set("x", Value::MakeNumber(static_cast<double>(event.x)));
    doc.Set("y", Value::MakeNumber(static_cast<double>(event.y)));
    doc.Set("mouseButtons", Value::MakeNumber(static_cast<double>(event.mouseButtons)));
    doc.Set("modifiers", Value::MakeNumber(static_cast<double>(event.modifiers)));
    doc.Set("keyCode", Value::MakeNumber(static_cast<double>(event.keyCode)));
    doc.Set("scanCode", Value::MakeNumber(static_cast<double>(event.scanCode)));
    doc.Set("extended", Value::MakeBool(event.extended));
    doc.Set("repeat", Value::MakeBool(event.repeat));
    return doc;
}

inline bool InputEventFromJson(const json::Value& doc, InputEvent& event)
{
    if (!doc.IsObject())
    {
        return false;
    }
    const json::Value* kind = doc.Find("kind");
    if (!kind || !kind->IsString())
    {
        return false;
    }
    const std::string& name = kind->StringValue();
    if (name == "move") event.type = InputEvent::Type::MouseMove;
    else if (name == "down") event.type = InputEvent::Type::MouseDown;
    else if (name == "up") event.type = InputEvent::Type::MouseUp;
    else if (name == "wheel") event.type = InputEvent::Type::Wheel;
    else if (name == "keyDown") event.type = InputEvent::Type::KeyDown;
    else if (name == "keyUp") event.type = InputEvent::Type::KeyUp;
    else if (name == "leave") event.type = InputEvent::Type::Leave;
    else return false;

    auto number = [&doc](const char* key, double fallback = 0.0) -> double {
        const json::Value* v = doc.Find(key);
        return v && v->IsNumber() ? v->NumberValue() : fallback;
    };
    event.displayIndex = static_cast<std::size_t>(std::max(0.0, number("display")));
    event.button = static_cast<int>(number("button"));
    event.wheelDelta = static_cast<int>(number("wheelDelta"));
    event.x = static_cast<float>(number("x"));
    event.y = static_cast<float>(number("y"));
    event.mouseButtons = static_cast<std::uint32_t>(number("mouseButtons"));
    event.modifiers = static_cast<std::uint32_t>(number("modifiers"));
    event.keyCode = static_cast<std::uint32_t>(number("keyCode"));
    event.scanCode = static_cast<std::uint32_t>(number("scanCode"));
    if (const json::Value* v = doc.Find("extended"); v && v->IsBool())
    {
        event.extended = v->BoolValue();
    }
    if (const json::Value* v = doc.Find("repeat"); v && v->IsBool())
    {
        event.repeat = v->BoolValue();
    }
    return true;
}

// ---- 壁纸属性值（properties 命令携带）----
inline json::Value PropertyValuesToJson(const core::PropertyValues& values)
{
    json::Value object = json::Value::MakeObject({});
    for (const auto& [key, value] : values)
    {
        object.Set(key, value);
    }
    return object;
}

inline bool PropertyValuesFromJson(const json::Value& doc, core::PropertyValues& out)
{
    if (!doc.IsObject())
    {
        return false;
    }
    core::PropertyValues values;
    for (const auto& [key, value] : doc.ObjectValue())
    {
        values[key] = value;
    }
    out = std::move(values);
    return true;
}

// ---- 系统状态（system 命令携带；与协议 v2 system 事件字段一致）----
inline json::Value SystemStateToJson(const core::SystemState& state)
{
    using json::Value;
    Value doc = Value::MakeObject({});
    doc.Set("unixMs", Value::MakeNumber(static_cast<double>(state.unixMs)));
    doc.Set("utcOffsetMinutes", Value::MakeNumber(state.utcOffsetMinutes));
    doc.Set("year", Value::MakeNumber(state.year));
    doc.Set("month", Value::MakeNumber(state.month));
    doc.Set("day", Value::MakeNumber(state.day));
    doc.Set("hour", Value::MakeNumber(state.hour));
    doc.Set("minute", Value::MakeNumber(state.minute));
    doc.Set("second", Value::MakeNumber(state.second));
    doc.Set("weekday", Value::MakeNumber(state.weekday));
    doc.Set("onAc", Value::MakeBool(state.onAcPower));
    doc.Set("hasBattery", Value::MakeBool(state.hasBattery));
    doc.Set("batteryPercent", Value::MakeNumber(state.batteryPercent));
    doc.Set("charging", Value::MakeBool(state.charging));
    doc.Set("monitorCount", Value::MakeNumber(state.monitorCount));
    doc.Set("primaryWidth", Value::MakeNumber(state.primaryWidth));
    doc.Set("primaryHeight", Value::MakeNumber(state.primaryHeight));
    doc.Set("dpi", Value::MakeNumber(state.dpi));
    doc.Set("scale", Value::MakeNumber(state.scale));
    doc.Set("sessionLocked", Value::MakeBool(state.sessionLocked));
    doc.Set("remoteSession", Value::MakeBool(state.remoteSession));
    doc.Set("fullscreenAppActive", Value::MakeBool(state.fullscreenAppActive));
    return doc;
}

inline bool SystemStateFromJson(const json::Value& doc, core::SystemState& out)
{
    if (!doc.IsObject())
    {
        return false;
    }
    core::SystemState state;
    auto number = [&doc](const char* key) -> double {
        const json::Value* v = doc.Find(key);
        return v && v->IsNumber() ? v->NumberValue() : 0.0;
    };
    auto boolean = [&doc](const char* key, bool fallback = false) -> bool {
        const json::Value* v = doc.Find(key);
        return v && v->IsBool() ? v->BoolValue() : fallback;
    };
    state.unixMs = static_cast<std::int64_t>(number("unixMs"));
    state.utcOffsetMinutes = static_cast<int>(number("utcOffsetMinutes"));
    state.year = static_cast<int>(number("year"));
    state.month = static_cast<int>(number("month"));
    state.day = static_cast<int>(number("day"));
    state.hour = static_cast<int>(number("hour"));
    state.minute = static_cast<int>(number("minute"));
    state.second = static_cast<int>(number("second"));
    state.weekday = static_cast<int>(number("weekday"));
    state.onAcPower = boolean("onAc", true);
    state.hasBattery = boolean("hasBattery");
    state.batteryPercent = static_cast<int>(number("batteryPercent"));
    state.charging = boolean("charging");
    state.monitorCount = static_cast<int>(number("monitorCount"));
    state.primaryWidth = static_cast<int>(number("primaryWidth"));
    state.primaryHeight = static_cast<int>(number("primaryHeight"));
    state.dpi = static_cast<int>(number("dpi"));
    state.scale = number("scale");
    state.sessionLocked = boolean("sessionLocked");
    state.remoteSession = boolean("remoteSession");
    state.fullscreenAppActive = boolean("fullscreenAppActive");
    out = state;
    return true;
}

// ---- 音频频谱帧（audio 命令携带；约 30Hz，128 段 0..1，保留 3 位小数减小 IPC 体积）----
inline json::Value AudioFrameToJson(const core::AudioFrame& frame)
{
    using json::Value;
    Value bands = Value::MakeArray({});
    for (const float band : frame.bands)
    {
        const double rounded = std::round(static_cast<double>(band) * 1000.0) / 1000.0;
        bands.Push(Value::MakeNumber(rounded));
    }
    Value doc = Value::MakeObject({});
    doc.Set("bands", std::move(bands));
    return doc;
}

inline bool AudioFrameFromJson(const json::Value& doc, core::AudioFrame& out)
{
    if (!doc.IsObject())
    {
        return false;
    }
    const json::Value* bands = doc.Find("bands");
    if (!bands || !bands->IsArray() || bands->ArrayValue().size() != core::kAudioBandCount)
    {
        return false;
    }
    core::AudioFrame frame;
    const auto& array = bands->ArrayValue();
    for (std::size_t i = 0; i < core::kAudioBandCount; ++i)
    {
        const json::Value& item = array[i];
        frame.bands[i] = item.IsNumber() ? static_cast<float>(item.NumberValue()) : 0.0f;
    }
    out = frame;
    return true;
}

}  // namespace lwp::players::ipc
