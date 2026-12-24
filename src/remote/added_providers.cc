#include "remote/added_providers.hpp"

#include "auth/api_key_store.hpp"
#include "session/session.hpp"
#include "util/file_lock.hpp"
#include "util/json_io.hpp"

#include <curl/curl.h>

#include <algorithm>
#include <cctype>
#include <memory>
#include <set>

namespace {

std::string providers_path() {
    return nebula_dir() + "/providers.json";
}

std::string trimmed(const std::string& text) {
    const auto begin = text.find_first_not_of(" \t\r\n");
    if (begin == std::string::npos)
        return {};
    return text.substr(begin, text.find_last_not_of(" \t\r\n") - begin + 1);
}

bool cloud_name(const std::string& text) {
    return !text.empty() && text.size() <= 100 && std::all_of(text.begin(), text.end(), [](unsigned char c) {
        return (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-';
    });
}

AddedProvider from_json(const json& entry) {
    auto text = [&](const char* key) {
        const auto found = entry.find(key);
        return found != entry.end() && found->is_string() ? found->get<std::string>() : std::string{};
    };
    AddedProvider provider{text("id"),
                           text("name"),
                           text("type"),
                           text("url"),
                           text("protocol"),
                           text("auth"),
                           text("resource"),
                           text("project"),
                           text("location"),
                           text("region"),
                           {},
                           0};
    if (const auto models = entry.find("models"); models != entry.end() && models->is_array())
        for (const auto& model : *models)
            if (model.is_string() && !model.get<std::string>().empty())
                provider.models.push_back(model);
    if (const auto window = entry.find("context_window"); window != entry.end() && window->is_number_integer())
        provider.context_window = std::max(0, window->get<int>());
    return provider;
}

json stored_list(const char* key) {
    const auto file = nebula::json_io::load_object(providers_path());
    const auto list = file.is_object() ? file.value(key, json::array()) : json::array();
    return list.is_array() ? list : json::array();
}

json stored_providers() {
    return stored_list("providers");
}

// Ids of removed providers are kept, so a chat that still names one says so
// instead of going to another provider. Adding the same name again revives it.
bool write_providers(const json& list, const std::string& saved_id, const std::string& removed_id = {}) {
    json removed = json::array();
    for (const auto& id : stored_list("removed"))
        if (id != saved_id && id != removed_id)
            removed.push_back(id);
    if (!removed_id.empty())
        removed.push_back(removed_id);
    return nebula::json_io::atomic_write_json(providers_path(), {{"providers", list}, {"removed", removed}});
}

// Ids already used by Nubols' own providers, commands and model prefixes.
bool reserved_id(const std::string& id) {
    static const std::set<std::string> names = {"codex",   "claude",     "claude-agent", "antigravity", "agy",
                                                "openai",  "anthropic",  "opencode",     "nvidia",      "firecrawl",
                                                "chatgpt", "configured", "add",          "test"};
    const auto& built_in = built_in_providers();
    return names.count(id) || std::any_of(built_in.begin(), built_in.end(), [&](const auto& provider) {
               return provider.id == id;
           });
}

std::string new_id(const std::string& name, const json& list) {
    std::string base;
    for (const unsigned char ch : name) {
        if (std::isalnum(ch) && ch < 128)
            base += static_cast<char>(std::tolower(ch));
        else if (!base.empty() && base.back() != '-')
            base += '-';
    }
    base.resize(std::min<size_t>(base.size(), 40));
    while (!base.empty() && base.back() == '-')
        base.pop_back();
    if (base.empty())
        base = "provider";
    if (reserved_id(base))
        base += "-api";
    auto taken = [&](const std::string& id) {
        return reserved_id(id) || std::any_of(list.begin(), list.end(), [&](const json& entry) {
                   return entry.is_object() && entry.value("id", "") == id;
               });
    };
    std::string id = base;
    for (int number = 2; taken(id); ++number)
        id = base + "-" + std::to_string(number);
    return id;
}

// A server's base address: "localhost:1234" and ".../v1/chat/completions" both
// become ".../v1". Empty with a message when it is not a usable web address.
std::string server_address(std::string text, std::string& error) {
    if (text.find("://") == std::string::npos)
        text = "http://" + text;
    const std::unique_ptr<CURLU, decltype(&curl_url_cleanup)> url(curl_url(), curl_url_cleanup);
    auto part = [&](CURLUPart name) {
        char* value = nullptr;
        std::string out;
        if (curl_url_get(url.get(), name, &value, 0) == CURLUE_OK && value)
            out = value;
        curl_free(value);
        return out;
    };
    const bool plain = std::all_of(text.begin(), text.end(), [](unsigned char c) {
        return c > 32 && c < 127;
    });
    if (!url || !plain || curl_url_set(url.get(), CURLUPART_URL, text.c_str(), 0) != CURLUE_OK || part(CURLUPART_HOST).empty()) {
        error = "Enter the server's address, such as http://localhost:1234/v1.";
        return {};
    }
    const auto scheme = part(CURLUPART_SCHEME);
    if (scheme != "http" && scheme != "https") {
        error = "The address must start with http:// or https://.";
        return {};
    }
    if (!part(CURLUPART_USER).empty() || !part(CURLUPART_PASSWORD).empty() || !part(CURLUPART_QUERY).empty()) {
        error = "Leave passwords and ?options out of the address. Put the key in its own field.";
        return {};
    }
    auto path = part(CURLUPART_PATH);
    auto drop_slashes = [&] {
        while (!path.empty() && path.back() == '/')
            path.pop_back();
    };
    drop_slashes();
    for (const std::string end : {"/chat/completions", "/responses", "/messages", "/models"})
        if (path.size() >= end.size() && path.compare(path.size() - end.size(), end.size(), end) == 0) {
            path.erase(path.size() - end.size());
            break;
        }
    drop_slashes();
    const auto port = part(CURLUPART_PORT);
    return scheme + "://" + part(CURLUPART_HOST) + (port.empty() ? "" : ":" + port) + (path.empty() ? "/v1" : path);
}

json field(const char* id, const char* label, const char* placeholder, json more = json::object()) {
    json out = {{"id", id}, {"label", label}, {"kind", "text"}, {"placeholder", placeholder}, {"required", true}};
    for (const auto& [key, value] : more.items())
        out[key] = value;
    return out;
}

} // namespace

std::string AddedProvider::base_url() const {
    if (type == "azure")
        return "https://" + resource + ".openai.azure.com/openai/v1";
    if (type == "google-vertex")
        return "https://" + (location == "global" ? std::string() : location + "-") + "aiplatform.googleapis.com/v1/projects/" +
               project + "/locations/" + location + "/endpoints/openapi";
    if (type == "amazon-bedrock")
        return "https://bedrock-mantle." + region + ".api.aws/v1";
    if (type == "openai")
        return "https://api.openai.com/v1";
    if (type == "anthropic")
        return "https://api.anthropic.com/v1";
    return url;
}

ProviderProtocol AddedProvider::wire_protocol() const {
    if (type == "openai" || type == "azure" || protocol == "responses")
        return ProviderProtocol::OpenAIResponses;
    if (type == "anthropic" || protocol == "messages")
        return ProviderProtocol::AnthropicMessages;
    return ProviderProtocol::OpenAIChatCompletions;
}

ProviderAuthType AddedProvider::auth_type() const {
    return wire_protocol() == ProviderProtocol::AnthropicMessages ? ProviderAuthType::AnthropicApiKey : ProviderAuthType::Bearer;
}

bool AddedProvider::lists_models() const {
    return type != "azure" && type != "google-vertex";
}

RuntimeModelInfo AddedProvider::route(const std::string& model) const {
    const auto wire = wire_protocol();
    const char* path = wire == ProviderProtocol::OpenAIResponses     ? "/responses"
                       : wire == ProviderProtocol::AnthropicMessages ? "/messages"
                                                                     : "/chat/completions";
    return {id + "/" + model,
            model,
            name,
            id,
            base_url() + path,
            wire,
            type == "custom" ? std::vector<std::string>{} : reasoning_efforts_for(model)};
}

json AddedProvider::to_json() const {
    json out = {{"id", id}, {"name", name}, {"type", type}, {"models", models}};
    for (const auto& [key, value] : std::vector<std::pair<const char*, std::string>>{{"url", url},
                                                                                     {"protocol", protocol},
                                                                                     {"auth", auth},
                                                                                     {"resource", resource},
                                                                                     {"project", project},
                                                                                     {"location", location},
                                                                                     {"region", region}})
        if (!value.empty())
            out[key] = value;
    if (context_window > 0)
        out["context_window"] = context_window;
    return out;
}

std::vector<AddedProvider> added_providers() {
    std::vector<AddedProvider> out;
    for (const auto& entry : stored_providers())
        if (entry.is_object())
            if (auto provider = from_json(entry); !provider.id.empty() && !provider.type.empty())
                out.push_back(std::move(provider));
    return out;
}

std::optional<AddedProvider> find_added_provider(const std::string& id) {
    if (id.empty())
        return std::nullopt;
    for (auto& provider : added_providers())
        if (provider.id == id)
            return provider;
    return std::nullopt;
}

const json& added_provider_types() {
    static const json types = [] {
        const json optional = {{"required", false}};
        const json key = {{"kind", "key"}};
        const json with_key = {{"kind", "key"}, {"when", {{"auth", "key"}}}};
        auto choice = [](std::initializer_list<std::pair<const char*, const char*>> options) {
            json list = json::array();
            for (const auto& [value, label] : options)
                list.push_back({{"value", value}, {"label", label}});
            return json{{"kind", "choice"}, {"options", std::move(list)}};
        };
        return json::array(
            {{{"id", "custom"},
              {"title", "Local or custom server"},
              {"description", "LM Studio, vLLM, llama.cpp, or Ollama on another computer"},
              {"fields",
               json::array({field("url", "Address", "http://localhost:1234/v1"),
                            field("api_key", "API key", "Only if the server asks for one", {{"kind", "key"}, {"required", false}}),
                            field("protocol", "API format", "",
                                  choice({{"chat_completions", "OpenAI Chat Completions"},
                                          {"responses", "OpenAI Responses"},
                                          {"messages", "Anthropic Messages"}})),
                            field("models", "Models", "Empty: ask the server", {{"kind", "models"}, {"required", false}}),
                            field("context_window", "Context size in tokens", "Empty: use the default",
                                  {{"kind", "number"}, {"required", false}})})}},
             {{"id", "azure"},
              {"title", "Azure OpenAI"},
              {"description", "Models deployed in your Azure resource"},
              {"fields", json::array({field("resource", "Resource name", "my-resource"),
                                      field("models", "Deployment names", "gpt-5.6-sol, my-deployment", {{"kind", "models"}}),
                                      field("auth", "Sign in with", "", choice({{"key", "API key"}, {"cli", "Azure CLI"}})),
                                      field("api_key", "API key", "", with_key)})}},
             {{"id", "google-vertex"},
              {"title", "Vertex AI"},
              {"description", "Gemini and partner models in your Google Cloud project"},
              {"fields",
               json::array({field("project", "Project ID", "my-project"), field("location", "Region", "global", optional),
                            field("models", "Models", "google/gemini-3-pro", {{"kind", "models"}}),
                            field("auth", "Sign in with", "", choice({{"cli", "Google Cloud CLI"}, {"key", "Access token"}})),
                            field("api_key", "Access token", "", with_key)})}},
             {{"id", "amazon-bedrock"},
              {"title", "Amazon Bedrock"},
              {"description", "Models with Bedrock's OpenAI-compatible API"},
              {"fields", json::array({field("region", "Region", "us-east-1"), field("api_key", "Bedrock API key", "", key),
                                      field("models", "Models", "Empty: ask Bedrock", {{"kind", "models"}, {"required", false}})})}},
             {{"id", "openai"},
              {"title", "OpenAI API"},
              {"description", "Pay per use with a key from platform.openai.com"},
              {"fields", json::array({field("api_key", "API key", "sk-…", key)})}},
             {{"id", "anthropic"},
              {"title", "Anthropic API"},
              {"description", "Pay per use with a key from platform.claude.com"},
              {"fields", json::array({field("api_key", "API key", "sk-ant-…", key)})}}});
    }();
    return types;
}

std::optional<AddedProvider> read_added_provider(const json& body, const std::optional<AddedProvider>& current, std::string& error) {
    auto fail = [&](std::string message) {
        error = std::move(message);
        return std::nullopt;
    };
    if (!body.is_object())
        return fail("Expected a JSON object.");
    const std::string type_id = current                                             ? current->type
                                : body.contains("type") && body["type"].is_string() ? body["type"].get<std::string>()
                                                                                    : "";
    const auto& types = added_provider_types();
    const auto type = std::find_if(types.begin(), types.end(), [&](const json& entry) {
        return entry.at("id") == type_id;
    });
    if (type == types.end())
        return fail("Choose a provider type.");

    json values = current ? current->to_json() : json::object();
    values["type"] = type_id;
    std::set<std::string> wanted = {"name"};
    for (const auto& entry : type->at("fields"))
        wanted.insert(entry.at("id").get<std::string>());
    for (const auto& key : wanted)
        if (body.contains(key) && key != "api_key")
            values[key] = body[key];

    // Models may come as typed text or as a list.
    std::vector<std::string> models;
    auto add_model = [&](std::string model) {
        model = trimmed(model);
        if (!model.empty() && std::find(models.begin(), models.end(), model) == models.end())
            models.push_back(std::move(model));
    };
    if (values.contains("models")) {
        const auto& given = values["models"];
        if (given.is_array()) {
            for (const auto& model : given)
                if (model.is_string())
                    add_model(model);
        } else if (given.is_string()) {
            std::string part;
            for (const char ch : given.get<std::string>() + "\n") {
                if (ch == ',' || ch == '\n') {
                    add_model(part);
                    part.clear();
                } else
                    part += ch;
            }
        }
        values["models"] = models;
    }
    for (const auto& model : models)
        if (model.size() > 200 || std::any_of(model.begin(), model.end(), [](unsigned char c) {
                return c <= 32 || c == 127;
            }))
            return fail("\"" + model + "\" is not a model name. Separate names with commas.");
    if (models.size() > 200)
        return fail("Enter at most 200 models.");

    if (values.contains("context_window")) {
        long long tokens = 0;
        const auto& given = values["context_window"];
        if (given.is_number_integer())
            tokens = given.get<long long>();
        else if (given.is_string()) {
            const auto text = trimmed(given.get<std::string>());
            if (!text.empty() && (text.size() > 9 || !std::all_of(text.begin(), text.end(), [](unsigned char c) {
                                      return std::isdigit(c);
                                  })))
                return fail("Enter the context size as a number of tokens, such as 32768.");
            tokens = text.empty() ? 0 : std::stoll(text);
        }
        if (tokens != 0 && (tokens < 1024 || tokens > 100000000))
            return fail("The context size must be at least 1024 tokens.");
        values["context_window"] = static_cast<int>(tokens);
    }

    for (const auto& entry : type->at("fields")) {
        const auto key = entry.at("id").get<std::string>();
        const auto kind = entry.at("kind").get<std::string>();
        const auto label = entry.at("label").get<std::string>();
        if (kind == "key" || kind == "number")
            continue; // Keys are checked by the caller, which knows about a saved one.
        if (kind == "models") {
            if (entry.at("required").get<bool>() && models.empty())
                return fail("Enter at least one name in " + label + ".");
            continue;
        }
        std::string value = values.contains(key) && values[key].is_string() ? trimmed(values[key].get<std::string>()) : "";
        if (kind == "choice") {
            const auto& options = entry.at("options");
            if (value.empty())
                value = options.front().at("value");
            if (std::none_of(options.begin(), options.end(), [&](const json& option) {
                    return option.at("value") == value;
                }))
                return fail("Choose a valid option for " + label + ".");
        } else if (value.empty() && entry.at("required").get<bool>()) {
            return fail("Enter the " + std::string(1, static_cast<char>(std::tolower(static_cast<unsigned char>(label[0])))) +
                        label.substr(1) + ".");
        }
        values[key] = value;
    }

    auto provider = from_json(values);
    provider.name = trimmed(provider.name);
    if (provider.name.empty())
        provider.name = type->at("title");
    if (provider.name.size() > 60 || std::any_of(provider.name.begin(), provider.name.end(), [](unsigned char c) {
            return c < 32 || c == 127;
        }))
        return fail("Use a name of up to 60 characters.");
    if (type_id == "custom") {
        provider.url = server_address(provider.url, error);
        if (provider.url.empty())
            return std::nullopt;
    }
    if (type_id == "azure") {
        // The portal shows the whole address; keep the name from it.
        if (const auto scheme = provider.resource.find("://"); scheme != std::string::npos)
            provider.resource.erase(0, scheme + 3);
        provider.resource = provider.resource.substr(0, provider.resource.find('.'));
        std::transform(provider.resource.begin(), provider.resource.end(), provider.resource.begin(), [](unsigned char c) {
            return static_cast<char>(std::tolower(c));
        });
        if (!cloud_name(provider.resource))
            return fail("Enter the Azure resource name, such as my-resource.");
    }
    if (type_id == "google-vertex") {
        if (provider.location.empty())
            provider.location = "global";
        if (!cloud_name(provider.project))
            return fail("Enter the Google Cloud project ID, such as my-project.");
        if (!cloud_name(provider.location))
            return fail("Enter a region such as us-central1, or global.");
    }
    if (type_id == "amazon-bedrock" && !cloud_name(provider.region))
        return fail("Enter an AWS region such as us-east-1.");
    return provider;
}

std::string save_added_provider(AddedProvider provider) {
    const nebula::persistence::FileLock lock(providers_path());
    auto list = stored_providers();
    if (provider.id.empty()) {
        provider.id = new_id(provider.name, list);
        list.push_back(provider.to_json());
    } else {
        bool found = false;
        for (auto& entry : list)
            if (entry.is_object() && entry.value("id", "") == provider.id) {
                entry = provider.to_json();
                found = true;
            }
        if (!found)
            return {};
    }
    return write_providers(list, provider.id) ? provider.id : std::string{};
}

bool remove_added_provider(const std::string& id) {
    const nebula::persistence::FileLock lock(providers_path());
    json kept = json::array();
    bool found = false;
    for (const auto& entry : stored_providers()) {
        if (entry.is_object() && entry.value("id", "") == id)
            found = true;
        else
            kept.push_back(entry);
    }
    if (!found || !write_providers(kept, {}, id))
        return false;
    clear_api_key(added_provider_key_id(id));
    return true;
}

bool added_provider_removed(const std::string& id) {
    const auto removed = stored_list("removed");
    return std::find(removed.begin(), removed.end(), json(id)) != removed.end();
}

std::string added_provider_key_id(const std::string& id) {
    return "provider-" + id;
}
