#pragma once

#include <optional>
#include <string>
#include <vector>

#include "remote/provider_protocol.hpp"

enum class ProviderAuthType {
    None,
    Bearer,
    AnthropicApiKey,
    ChatGptOAuth,
};

struct ProviderDefinition {
    std::string id;
    std::string display_name;
    ProviderAuthType auth_type = ProviderAuthType::None;
    std::string models_url;
    std::string api_key_env;
};

struct RuntimeModelInfo {
    std::string slug;
    std::string display_name;
    std::string description;
    std::string provider;
    std::string url;
    ProviderProtocol protocol = ProviderProtocol::InternalSse;
    // Reasoning effort options this model accepts (verbatim provider values,
    // for example none/low/medium/high/xhigh/max). Empty when unsupported or
    // unknown. Grounded in the models.dev catalog with the Codex 5.6 family
    // set; falls back to the standard four levels for unrecognized models.
    std::vector<std::string> reasoning_efforts;
};

const std::vector<ProviderDefinition>& built_in_providers();
std::optional<ProviderDefinition> find_provider(const std::string& id);

// OpenCode Go gateway base URL (NUBOLS_OPENCODE_GO_BASE_URL override, otherwise the
// public zen/go endpoint).
std::string opencode_go_base_url();

// OpenRouter API base URL (NUBOLS_OPENROUTER_BASE_URL override, otherwise
// https://openrouter.ai/api/v1).
std::string openrouter_base_url();

// Ollama's OpenAI-compatible base URL (NUBOLS_OLLAMA_BASE_URL override,
// otherwise http://localhost:11434/v1).
std::string ollama_base_url();

// Models that Nubols can expose without querying a provider-specific catalog.
const std::vector<RuntimeModelInfo>& built_in_runtime_models();

std::optional<RuntimeModelInfo> find_built_in_runtime_model(const std::string& slug);

// Includes built-in routes and dynamic Codex fallback resolution.
std::optional<RuntimeModelInfo> find_runtime_model(const std::string& slug);

// Resolve provider-owned dynamic model IDs using the provider's documented
// endpoint families. Returns nullopt when the provider has no inference policy.
std::optional<RuntimeModelInfo> infer_provider_model_route(const std::string& provider, const std::string& model_id);

// Resolve an explicit model selection to the runtime provider that owns it.
// Unknown slugs remain Codex models for compatibility with the dynamic
// ChatGPT model catalog.
RuntimeModelInfo resolve_runtime_model(const std::string& slug);

// Per-model reasoning effort options, keyed by the bare model id. Verbatim
// values from the models.dev catalog (opencode-go provider entries) and the
// Codex/ChatGPT family; the default four levels apply to unknown models.
const std::vector<std::string>& reasoning_efforts_for(const std::string& model_id);

// What to tell the user when a request to `url` got no answer: which provider
// it was, and what to do about it. `code` is the CURLcode.
std::string connection_error(const std::string& url, int code);

// True when the token is a valid reasoning effort value across the provider
// catalogs (none, minimal, low, medium, high, xhigh, max).
bool valid_reasoning_effort(const std::string& effort);

// Provider-reported context windows; zero means unknown. No network access.
void record_model_context_window(const std::string& provider, const std::string& model, int tokens);
int model_context_window(const std::string& provider, const std::string& model);
// The window and where it came from: "provider" (reported at run time or
// remembered from an earlier run), "models.dev" (registry), or "" (unknown).
struct ContextWindowInfo {
    int tokens = 0;
    std::string source;
};
ContextWindowInfo model_context_window_details(const std::string& provider, const std::string& model);
