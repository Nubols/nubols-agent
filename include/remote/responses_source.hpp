#pragma once

#include "remote/event_source.hpp"
#include "remote/tool_protocol.hpp"
#include "util/json.hpp"

#include <atomic>
#include <memory>
#include <string>

using json = nebula::Json;

// Pure protocol conversion shared by Codex OAuth and API-key providers.
json build_openai_responses_request(const json& agent_request, const json& settings, remote::ToolNameMap* names = nullptr,
                                    const std::string& prompt_cache_key = "");

json build_chatgpt_responses_request(const json& agent_request, const json& settings, remote::ToolNameMap* names = nullptr,
                                     const std::string& affinity = "");

// Generic OpenAI Responses-compatible source using provider API-key auth.
// Codex uses the same wire adapter through its separate OAuth source.
std::unique_ptr<EventSource> make_responses_source(const std::string& url, const json& agent_request, std::atomic<bool>* stop_flag,
                                                   const std::string& provider, std::string token = {});
