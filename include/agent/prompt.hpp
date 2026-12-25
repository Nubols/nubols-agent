#pragma once
#include <optional>
#include <string>

/// Fills in {{date}} and {{model}}; any other braces stay as written.
std::string render_instructions(const std::string& text, const std::string& model);

/// The start of every system prompt: the instructions, then what the runtime's
/// host adds. The session adds its folder, security mode, skills, MCPs and rules.
/// `own_instructions` replaces the text Nubols ships; without it, that text is used.
std::string build_hard_prompt(const std::optional<std::string>& own_instructions, const std::string& model);
