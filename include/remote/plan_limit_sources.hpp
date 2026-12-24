#pragma once

#include "json.hpp"
#include "runtime/usage/plan_limits.hpp"

#include <chrono>
#include <vector>

// Asks subscription providers how much of each plan window is used, instead of
// waiting for the next turn to report it:
//   ChatGPT      GET chatgpt.com/backend-api/wham/usage (what the Codex CLI reads)
//   OpenCode Go  GET opencode.ai/zen/go/v1/usage (what the OpenCode CLI reads)
//   Antigravity  agy usage --json
// Signed-out providers are skipped, and each is asked at most once a minute.
// Returns when all have answered or after `wait`; late answers are still recorded.
void refresh_plan_limits(std::chrono::milliseconds wait);

// Their answers as windows. Anything unexpected is left out.
std::vector<nebula::runtime::PlanWindow> chatgpt_usage_windows(const nlohmann::json& response);
std::vector<nebula::runtime::PlanWindow> opencode_usage_windows(const nlohmann::json& response);
std::vector<nebula::runtime::PlanWindow> antigravity_usage_windows(const nlohmann::json& response, long long now);
