#pragma once

#include "util/json.hpp"

#include <optional>
#include <string>
#include <utility>
#include <vector>

// Model token limits and API list prices from the models.dev catalog
// (https://models.dev).
//
// A trimmed snapshot (resources/models/registry.json, regenerated with
// scripts/update-model-registry.py) is compiled in, so lookups work offline
// from the first run. Long-running processes refresh it at most once a day
// into <cache>/models.json; that copy replaces the snapshot when newer.
// Windows a provider reports at run time (Claude Code, ChatGPT) are kept in
// <cache>/context-windows.json and take priority over the catalog.

struct ModelLimits {
    int context = 0;
    int input = 0;  // 0 when the catalog has no separate input cap.
    int output = 0; // 0 when unknown.
};

// Points the registry at its cache directory (normally <nubols-dir>/cache).
// Before this call, only the compiled-in snapshot is used.
void configure_model_registry(const std::string& cache_directory);

// Catalog limits for a Nubols provider and model ID, or nullopt when unknown.
// Provider prefixes ("google/…") and selector options ("[1m]") are ignored.
std::optional<ModelLimits> registry_model_limits(const std::string& provider, const std::string& model);

// Catalog API prices as a Nubols pricing snapshot (USD per million tokens,
// cache rates and context tiers; see docs/config.md#usage-pricing-snapshots),
// or an empty object when the catalog has no prices for the model.
nebula::Json registry_model_prices(const std::string& provider, const std::string& model);

// A window the provider reported, remembered across restarts. 0 when none.
int remembered_context_window(const std::string& provider, const std::string& model);
void remember_context_window(const std::string& provider, const std::string& model, int tokens);

// The names /models showed, remembered across restarts so the start screen
// can use them without asking providers. Keyed by the model id without its
// provider prefix; empty when never seen.
void remember_model_names(const std::vector<std::pair<std::string, std::string>>& slug_and_name);
std::string remembered_model_name(const std::string& model);

// OpenAI's model list says GPT-6.3-Astra where OpenAI writes GPT-6.3 Astra.
// Other names are returned as they are.
std::string clean_model_name(std::string name);

// "bundled 2026-11-27" or "downloaded 2026-11-28": where catalog limits come from.
std::string model_registry_source();

// Allows background refreshes for this long-running process (TUI, --serve).
// NUBOLS_MODELS_FETCH=0 disables them regardless.
void enable_model_registry_refresh(bool enabled);
// Called on each model request. Once the process has run for 30 seconds, it
// starts at most one short-lived refresh per day, which downloads the catalog
// when the cached copy is more than a day old (sending its ETag). No thread
// waits while idle. stop_model_registry_refresh() cancels and joins it.
void model_registry_activity();
void stop_model_registry_refresh();

// Downloads the catalog now when the cached copy is more than a day old, or
// always with force, sending the saved ETag. On failure the current data stays.
bool refresh_model_registry(const std::string& url, bool force, std::string* error = nullptr);

// Trims a full models.dev catalog to the providers in the compiled-in
// snapshot, in the snapshot's format. Exposed for tests.
std::string trim_model_catalog(const std::string& catalog_json, const std::string& updated);
