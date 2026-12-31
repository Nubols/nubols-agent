#pragma once

#include "runtime/usage/plan_limits.hpp"
#include "util/json.hpp"

#include <chrono>
#include <string>
#include <vector>

// Asks subscription providers how much of each plan window is used, instead of
// waiting for the next turn to report it:
//   OpenCode Go  GET opencode.ai/zen/go/v1/usage (what the OpenCode CLI reads)
//   Antigravity  agy usage --json
// ChatGPT is not asked: OpenAI offers other apps no way to, and the Codex CLI's
// sign-in is not Nubols' to use. Its limits show at chatgpt.com/settings/usage.
// Signed-out providers are skipped, and each is asked at most once a minute, or
// every ten seconds while nothing is known.
// Returns when all have answered or after `wait`; late answers are still recorded.
void refresh_plan_limits(std::chrono::milliseconds wait);

// The providers above that can be asked now, by the names their windows have.
std::vector<std::string> plan_limit_providers();

// Their answers as windows. Anything unexpected is left out.
std::vector<nebula::runtime::PlanWindow> opencode_usage_windows(const nebula::Json& response);
std::vector<nebula::runtime::PlanWindow> antigravity_usage_windows(const nebula::Json& response, long long now);
