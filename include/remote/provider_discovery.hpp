#pragma once

#include "remote/model_catalog.hpp"
#include "util/json.hpp"

#include <string>
#include <vector>

using json = nebula::Json;

// The ids of the chat models in an added provider's /models answer.
std::vector<std::string> listed_model_ids(const std::string& type, const json& response);

// Parses an OpenAI-style GET /models response and keeps only models for which
// Nubols has an explicit, safe wire-protocol route.
std::vector<RuntimeModelInfo> parse_provider_models(const std::string& provider, const json& response, std::string* warning = nullptr);

// Returns an empty list without error when the provider has no configured key.
// This keeps the built-in model pack usable before credentials are available.
std::vector<RuntimeModelInfo> discover_provider_models(const std::string& provider, std::string* warning = nullptr);

// Discovers every provider with a models catalog (OpenCode Go, OpenRouter,
// Ollama) in parallel. Each warning names its provider. Unconfigured
// providers, and an Ollama server that is not running, contribute nothing.
std::vector<RuntimeModelInfo> discover_catalog_models(std::vector<std::string>* warnings = nullptr);
