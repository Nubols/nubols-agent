#pragma once
#include <string>

/// Fills in {{date}} and {{model}}; any other braces stay as written.
std::string render_instructions(const std::string& text, const std::string& model);

/// The start of every system prompt: the instructions, then what the runtime's
/// host adds. The session adds its folder, security mode, skills, MCPs and rules.
std::string build_hard_prompt(const std::string& instructions, const std::string& model);
