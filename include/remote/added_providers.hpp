#pragma once

#include "remote/model_catalog.hpp"
#include "util/json.hpp"

#include <optional>
#include <string>
#include <vector>

// Providers the user added in Settings or with /auth add: a local or custom
// server, Azure OpenAI, Vertex AI, Amazon Bedrock, or an OpenAI or Anthropic
// API key. They live in NUBOLS_DIR/providers.json, which a project's own
// configuration cannot change; keys stay in the credential store.
struct AddedProvider {
    std::string id; // Never changes: chats refer to "<id>/<model>".
    std::string name;
    std::string type; // custom, azure, google-vertex, amazon-bedrock, openai or anthropic
    std::string url;  // custom: base address, such as http://localhost:1234/v1
    std::string protocol;
    std::string auth; // "key", or "cli" for Azure CLI and Google Cloud sign-in
    std::string resource;
    std::string project;
    std::string location;
    std::string region;
    std::vector<std::string> models; // Typed by the user; others are discovered.
    int context_window = 0;          // custom: 0 when not set

    // Where requests go, without the endpoint: every address comes from here.
    std::string base_url() const;
    ProviderProtocol wire_protocol() const;
    ProviderAuthType auth_type() const;
    // Lists its models at base_url() + "/models".
    bool lists_models() const;
    RuntimeModelInfo route(const std::string& model) const;
    nebula::Json to_json() const;
};

std::vector<AddedProvider> added_providers();
std::optional<AddedProvider> find_added_provider(const std::string& id);

// The kinds of provider and the fields each asks for. The app and the terminal
// both build their forms from this.
const nebula::Json& added_provider_types();

// Reads a submitted form over `current` (when editing). Sets error to a message
// for the user when something is missing or not usable.
std::optional<AddedProvider> read_added_provider(const nebula::Json& body, const std::optional<AddedProvider>& current,
                                                 std::string& error);

// Saves it, giving a new one its id. Returns the id, or "" on failure.
std::string save_added_provider(AddedProvider provider);
bool remove_added_provider(const std::string& id);
// Whether a provider with this id was added once and then removed.
bool added_provider_removed(const std::string& id);

// Its saved key's name in the credential store.
std::string added_provider_key_id(const std::string& id);
