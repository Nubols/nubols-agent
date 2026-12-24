#pragma once
#include "runtime/configuration/commands.hpp"
#include <string>
nebula::Json http_command_result(const nebula::runtime::CommandOutcome& result, const std::string& chat, const std::string& name);
