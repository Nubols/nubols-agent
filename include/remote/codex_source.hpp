#pragma once

#include "runtime/usage/plan_limits.hpp"

#include "remote/event_source.hpp"
#include "util/json.hpp"
#include <map>
#include <string>
#include <vector>

#include <atomic>
#include <memory>
#include <string>

using json = nebula::Json;

// Plan windows from a ChatGPT-plan response's x-codex-{primary,secondary}-*
// headers (names lower-cased); empty when the response has none.
std::vector<nebula::runtime::PlanWindow> codex_plan_windows(const std::map<std::string, std::string>& headers, long long now);

std::unique_ptr<EventSource> make_chatgpt_source(const json& agent_request, std::atomic<bool>* stop_flag);
