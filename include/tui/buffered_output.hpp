#pragma once
#include "util/json.hpp"
#include <string>
#include <vector>

namespace tui {
struct BufferedRunOutput {
    std::string text;
    std::string thinking;

    struct ToolLine {
        std::string name;
        nebula::Json args = nebula::Json::object();
        nebula::Json result = nebula::Json::object();
        bool has_result = false;
    };
    std::vector<ToolLine> tools;
};
} // namespace tui
