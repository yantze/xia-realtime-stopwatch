#pragma once

#include "logic.hpp"

#include <cJSON.h>

#include <optional>
#include <string>

namespace xia {

class Audio;
class Network;

struct ToolContext {
    Audio& audio;
    const Network& network;
    Mode mode;
};

bool addToolDefinitions(cJSON* session);
std::string runTool(const std::string& name, const std::optional<std::string>& arguments,
                    const ToolContext& context);

}  // namespace xia
