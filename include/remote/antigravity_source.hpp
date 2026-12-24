#pragma once

#include "remote/event_source.hpp"
#include "remote/model_catalog.hpp"
#include "util/json.hpp"
#include <atomic>
#include <functional>
#include <memory>
#include <string>
#include <vector>

using AntigravityToolRunner = std::function<nebula::Json(const std::string& name, const nebula::Json& args)>;
void set_antigravity_tool_runner(AntigravityToolRunner runner);

std::unique_ptr<EventSource> make_antigravity_source(const nebula::Json& request, const std::string& model,
                                                     std::atomic<bool>* stop_flag);

nebula::Json antigravity_status();
// Non-blocking check: true only when a recent probe confirmed sign-in.
bool antigravity_cached_authenticated();
// The Antigravity CLI path (NUBOLS_ANTIGRAVITY_CLI, PATH, ~/.local/bin), or "" when absent.
std::string antigravity_executable();
// Drops the cached sign-in check, e.g. after running `agy acp --login`.
void antigravity_forget_status();
// Starts a process ahead of the chat's next turn, unless it has one already.
void antigravity_prewarm(const std::string& chat = "");
// Closes processes no turn has used for a while.
void antigravity_close_idle();
std::vector<RuntimeModelInfo> antigravity_models(const nebula::Json& status);
