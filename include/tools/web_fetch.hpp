#pragma once

#include <cstddef>
#include <string>

#include "util/json.hpp"

constexpr std::size_t MAX_TOOL_OUTPUT = 100000;

nebula::Json web_fetch(const std::string& url);
nebula::Json handle_web_fetch(const nebula::Json& args);
