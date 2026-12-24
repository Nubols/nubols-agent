#pragma once

#include "util/json.hpp"

#include <string>

// The models a person can choose from in one list, with the default first and
// the chat's own choice marked.
namespace nebula::runtime {

// Asks every provider that is set up. Rows: name, provider, provider_name,
// url, model, efforts, effort, default and current. "warnings" are providers
// that could not answer.
nebula::Json model_choices(const std::string& chat);

// Warms what model_choices reads on a short-lived background thread; nothing
// happens while it is fresh.
void prefetch_models();
// Waits for a running prefetch; call once at shutdown.
void stop_model_prefetch();

// Saves the model new chats use. An empty effort leaves the saved one.
// Returns what the user should know about it, or "". Throws when not saved.
struct DefaultModelSaved {
    bool applies = true; // false when the project's own configuration wins
    std::string notice;
};
DefaultModelSaved save_default_model(const std::string& provider, const std::string& url, const std::string& model,
                                     const std::string& effort);

} // namespace nebula::runtime
