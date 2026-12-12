#pragma once
#include "runtime/configuration/commands.hpp"
#include <string>
nlohmann::json http_command_result(const nebula::runtime::CommandOutcome& result, const std::string& chat, const std::string& name);
