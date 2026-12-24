#pragma once
#include "remote/event_source.hpp"
#include "remote/tool_protocol.hpp"
#include "util/json.hpp"
#include <atomic>
#include <memory>

using json = nebula::Json;

// Pure protocol conversion used by the runtime and keyless contract tests.
json build_openai_chat_completions_request(const json& agent_request, const json& settings, remote::ToolNameMap* names = nullptr);

// Creates an EventSource that talks to an OpenAI-compatible endpoint
// (NVIDIA, OpenAI, etc.). Converts the agent's internal request format
// to OpenAI format and translates the streaming delta response back into
// the internal SSE event types.
//
// Required config fields:
//   url      → e.g. https://integrate.api.nvidia.com/v1/chat/completions
//   model    → e.g. deepseek-ai/deepseek-v4-flash
//   api_key  → Bearer token (supports "$VAR" expansion)
//
// Optional config fields:
//   thinking          (bool, default true)  — enable reasoning output
//   reasoning_effort  (string, default "high")
//   temperature       (number, default 1)
//   top_p             (number, default 0.95)
//   max_tokens        (int,    default 16384)

std::unique_ptr<EventSource>
make_openai_chat_completions_source(const std::string& url,
                                    const json& agent_request, // internal format: {messages, system, tools}
                                    std::atomic<bool>* stop_flag, const std::string& provider = "", std::string token = {});
