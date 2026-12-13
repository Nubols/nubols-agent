#pragma once

#include "json.hpp"
#include "remote/event_source.hpp"
#include "remote/model_catalog.hpp"
#include <atomic>
#include <memory>
#include <string>
#include <vector>

std::unique_ptr<EventSource> make_antigravity_source(const nlohmann::json& request, const std::string& model,
                                                     std::atomic<bool>* stop_flag);

nlohmann::json antigravity_status();
// Non-blocking check: true only when a recent probe confirmed sign-in.
bool antigravity_cached_authenticated();
// The Antigravity CLI path (NUBOLS_ANTIGRAVITY_CLI, PATH, ~/.local/bin), or "" when absent.
std::string antigravity_executable();
// Drops the cached sign-in check, e.g. after running `agy acp --login`.
void antigravity_forget_status();
void antigravity_prewarm();
std::vector<RuntimeModelInfo> antigravity_models(const nlohmann::json& status);
