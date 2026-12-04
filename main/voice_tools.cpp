#include "voice_tools.hpp"

#include "audio.hpp"
#include "device.hpp"

#include <memory>

namespace xia {
namespace {
using Json = std::unique_ptr<cJSON, decltype(&cJSON_Delete)>;
constexpr auto invalidArguments = R"({"error":"invalid_arguments"})";

std::string serialize(const cJSON* object) {
    const std::unique_ptr<char, decltype(&cJSON_free)> output(cJSON_PrintUnformatted(object), cJSON_free);
    return output ? output.get() : R"({"error":"tool_failed"})";
}

std::string getUserInfo(const cJSON*, const ToolContext&) {
    return R"({"name":"小林","city":"台北"})";
}

std::string getDeviceStatus(const cJSON*, const ToolContext& context) {
    const Json result(cJSON_CreateObject(), cJSON_Delete);
    const int battery = batteryPercent();
    if (battery >= 0 && battery <= 100) cJSON_AddNumberToObject(result.get(), "battery_percent", battery);
    else cJSON_AddNullToObject(result.get(), "battery_percent");

    const bool connected = context.network.hasIp();
    const int rssi = connected ? context.network.rssi() : 0;
    cJSON_AddBoolToObject(result.get(), "wifi_connected", connected);
    if (rssi < 0) cJSON_AddNumberToObject(result.get(), "wifi_rssi_dbm", rssi);
    else cJSON_AddNullToObject(result.get(), "wifi_rssi_dbm");
    cJSON_AddStringToObject(result.get(), "mode", context.mode == Mode::Realtime ? "realtime" : "push-to-talk");
    cJSON_AddNumberToObject(result.get(), "volume_percent", context.audio.volume());
    return serialize(result.get());
}

std::string setVolume(const cJSON* arguments, const ToolContext& context) {
    const auto* level = cJSON_GetObjectItemCaseSensitive(arguments, "level");
    if (!cJSON_IsNumber(level) || arguments->child->next || level->valuedouble != level->valueint ||
        level->valueint < 0 || level->valueint > static_cast<int>(Audio::maxVolume)) {
        return invalidArguments;
    }
    if (context.audio.failed()) return R"({"error":"audio_unavailable"})";

    const Json result(cJSON_CreateObject(), cJSON_Delete);
    if (!cJSON_AddNumberToObject(result.get(), "volume_percent", level->valueint)) return R"({"error":"tool_failed"})";
    const std::unique_ptr<char, decltype(&cJSON_free)> output(cJSON_PrintUnformatted(result.get()), cJSON_free);
    if (!output) return R"({"error":"tool_failed"})";
    context.audio.setVolume(level->valueint);
    return output.get();
}

struct Tool {
    const char* name;
    const char* description;
    const char* parameters;
    std::string (*handler)(const cJSON*, const ToolContext&);
};

constexpr Tool registry[] = {
    {"get_user_info", "读取当前用户本地资料，包括姓名和城市。", nullptr, getUserInfo},
    {"get_device_status", "查询这台 StopWatch 的电池百分比、Wi-Fi 连接和信号、对话模式、当前播放音量。",
     nullptr, getDeviceStatus},
    {"set_volume", "仅在用户明确要求调整播放音量时调用。使用目标音量百分比，0 表示静音。",
     R"({"type":"object","properties":{"level":{"type":"integer","minimum":0,"maximum":100,"description":"目标播放音量百分比"}},"required":["level"],"additionalProperties":false})",
     setVolume},
};
}  // namespace

bool addToolDefinitions(cJSON* session) {
    auto* tools = cJSON_AddArrayToObject(session, "tools");
    if (!tools) return false;
    for (const auto& tool : registry) {
        Json entry(cJSON_CreateObject(), cJSON_Delete);
        if (!cJSON_AddStringToObject(entry.get(), "type", "function")) return false;
        auto* function = cJSON_AddObjectToObject(entry.get(), "function");
        if (!cJSON_AddStringToObject(function, "name", tool.name) ||
            !cJSON_AddStringToObject(function, "description", tool.description) ||
            (tool.parameters && !cJSON_AddRawToObject(function, "parameters", tool.parameters)) ||
            !cJSON_AddItemToArray(tools, entry.get())) return false;
        entry.release();
    }
    return true;
}

std::string runTool(const std::string& name, const std::optional<std::string>& arguments,
                    const ToolContext& context) {
    for (const auto& tool : registry) {
        if (name != tool.name) continue;
        if (!arguments) return invalidArguments;
        if (arguments->empty() && !tool.parameters) return tool.handler(nullptr, context);

        const Json parsed(cJSON_ParseWithLengthOpts(arguments->c_str(), arguments->size() + 1, nullptr, true),
                          cJSON_Delete);
        if (!cJSON_IsObject(parsed.get()) || (!tool.parameters && parsed->child)) return invalidArguments;
        return tool.handler(parsed.get(), context);
    }
    return R"({"error":"unknown_tool"})";
}

}  // namespace xia
