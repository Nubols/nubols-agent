#include "remote/provider_discovery.hpp"
#include "platform/tls.hpp"

#include "config/config.hpp"
#include "remote/added_providers.hpp"
#include "remote/provider_protocol.hpp"

#include <curl/curl.h>

#include <algorithm>
#include <chrono>
#include <future>
#include <map>
#include <mutex>
#include <set>

namespace {

size_t append_response(char* data, size_t size, size_t count, void* context) {
    auto* output = static_cast<std::string*>(context);
    output->append(data, size * count);
    return size * count;
}

std::string string_field(const json& item, std::initializer_list<const char*> keys) {
    for (const auto* key : keys) {
        const auto value = item.find(key);
        if (value != item.end() && value->is_string() && !value->get_ref<const std::string&>().empty())
            return value->get<std::string>();
    }
    return {};
}

std::string model_id(const json& item) {
    if (item.is_string())
        return item.get<std::string>();
    return string_field(item, {"id", "slug"});
}

} // namespace

// Not for conversations: embeddings, speech, images and the like.
static bool chat_model(const std::string& type, const std::string& id) {
    if (type == "openai" && id.rfind("gpt-", 0) != 0 && id.rfind("chatgpt-", 0) != 0 &&
        !(id.size() > 1 && id[0] == 'o' && id[1] >= '0' && id[1] <= '9'))
        return false;
    for (const char* word : {"embed", "rerank", "whisper"})
        if (id.find(word) != std::string::npos)
            return false;
    if (type == "openai")
        for (const char* word : {"audio", "realtime", "image", "transcribe", "tts", "search", "instruct"})
            if (id.find(word) != std::string::npos)
                return false;
    return true;
}

std::vector<std::string> listed_model_ids(const std::string& type, const json& response) {
    std::vector<std::string> ids;
    if (response.is_object() && response.contains("data") && response["data"].is_array())
        for (const auto& item : response["data"])
            if (auto id = model_id(item); !id.empty() && chat_model(type, id))
                ids.push_back(std::move(id));
    return ids;
}

std::vector<RuntimeModelInfo> parse_provider_models(const std::string& provider, const json& response, std::string* warning) {
    if (warning)
        warning->clear();
    const json* items = nullptr;
    if (response.is_array())
        items = &response;
    else if (response.is_object() && response.contains("data") && response["data"].is_array())
        items = &response["data"];
    else if (response.is_object() && response.contains("models") && response["models"].is_array())
        items = &response["models"];
    if (!items) {
        if (warning)
            *warning = "Provider model response has no model array.";
        return {};
    }

    std::vector<RuntimeModelInfo> result;
    std::set<std::string> seen;
    const auto added = find_added_provider(provider);
    for (const json& item : *items) {
        std::string id = model_id(item);
        if (id.empty() || (added && !chat_model(added->type, id)))
            continue;
        const std::string prefix = provider + "/";
        if (id.rfind(prefix, 0) != 0)
            id = prefix + id;
        auto route = added ? std::optional(added->route(id.substr(prefix.size()))) : find_runtime_model(id);
        if (!route) {
            continue;
        }
        // Prefer richer provider metadata when OpenCode adds it. The current
        // response only contains IDs, but this makes discovery self-updating
        // if endpoint/protocol fields are exposed later.
        if (item.is_object()) {
            const json limits = item.value("limit", json::object());
            // vLLM reports max_model_len.
            const json window =
                item.value("context_window",
                           item.value("context_length",
                                      item.value("max_model_len", limits.is_object() ? limits.value("context", json(0)) : json(0))));
            if (window.is_number_integer())
                record_model_context_window(provider, id, window.get<int>());
            const std::string endpoint = string_field(item, {"endpoint", "url"});
            std::string protocol = string_field(item, {"protocol", "api"});
            const std::string package = string_field(item, {"package", "sdk"});
            if (protocol.empty()) {
                if (package.find("anthropic") != std::string::npos)
                    protocol = "messages";
                else if (package.find("openai-compatible") != std::string::npos)
                    protocol = "chat_completions";
                else if (package.find("openai") != std::string::npos)
                    protocol = "responses";
            }
            if (protocol.empty()) {
                if (endpoint.find("/responses") != std::string::npos)
                    protocol = "responses";
                else if (endpoint.find("/chat/completions") != std::string::npos)
                    protocol = "chat_completions";
                else if (endpoint.find("/messages") != std::string::npos)
                    protocol = "messages";
            }
            if (!endpoint.empty())
                route->url = endpoint;
            if (!endpoint.empty() || !protocol.empty()) {
                route->protocol = resolve_provider_protocol(provider, route->slug, route->url, protocol);
            }
            const auto name = string_field(item, {"display_name", "name"});
            if (!name.empty())
                route->display_name = name;
            const std::string description = string_field(item, {"description", "info"});
            if (!description.empty())
                route->description = description;
        }
        if (seen.insert(route->slug).second)
            result.push_back(*route);
    }
    return result;
}

std::vector<RuntimeModelInfo> discover_provider_models(const std::string& provider, std::string* warning) {
    if (warning)
        warning->clear();
    const auto definition = find_provider(provider);
    if (!definition || definition->models_url.empty())
        return {};
    const auto added = find_added_provider(provider);
    // Ollama needs no key; other providers are listed only once connected.
    const bool keyless = definition->auth_type == ProviderAuthType::None || (added && added->type == "custom");
    const std::string api_key = config_get_api_key(provider);
    if (api_key.empty() && !keyless)
        return {};

    // Models endpoints follow the same base as inference, so a mirror, proxy or
    // remote Ollama keeps discovery and generation on one server.
    std::string models_url = definition->models_url;
    if (provider == "opencode-go")
        models_url = opencode_go_base_url() + "/models";
    else if (provider == "openrouter")
        models_url = openrouter_base_url() + "/models";
    else if (provider == "ollama")
        models_url = ollama_base_url() + "/models";

    // Pickers list models repeatedly; reuse a recent successful catalog for
    // the same endpoint and credential. Failures are always retried.
    struct CachedCatalog {
        std::chrono::steady_clock::time_point expires;
        std::vector<RuntimeModelInfo> models;
    };
    static std::mutex cache_mutex;
    static std::map<std::string, CachedCatalog> cache;
    const std::string cache_key = provider + '\n' + models_url + '\n' + api_key;
    {
        const std::lock_guard lock(cache_mutex);
        const auto found = cache.find(cache_key);
        if (found != cache.end() && std::chrono::steady_clock::now() < found->second.expires)
            return found->second.models;
    }

    CURL* curl = curl_easy_init();
    nebula::platform::configure_curl_tls(curl);
    if (!curl) {
        if (warning)
            *warning = "Unable to initialize provider model discovery.";
        return {};
    }
    std::string body;
    struct curl_slist* headers = nullptr;
    if (!api_key.empty()) {
        const bool messages = definition->auth_type == ProviderAuthType::AnthropicApiKey;
        const std::string authorization = (messages ? "x-api-key: " : "Authorization: Bearer ") + api_key;
        headers = curl_slist_append(headers, authorization.c_str());
        if (messages)
            headers = curl_slist_append(headers, "anthropic-version: 2023-06-01");
    }
    headers = curl_slist_append(headers, "Accept: application/json");
    curl_easy_setopt(curl, CURLOPT_URL, models_url.c_str());
    curl_easy_setopt(curl, CURLOPT_HTTPHEADER, headers);
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, append_response);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, &body);
    // A local server on loopback answers in <1 ms; 250 ms avoids Windows' 2 s
    // closed-port TCP delay while still giving a running Ollama plenty of time.
    curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT_MS, added && keyless ? 1000L : keyless ? 250L : 5000L);
    curl_easy_setopt(curl, CURLOPT_TIMEOUT_MS, keyless ? 2000L : 10000L);
    curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);
    const CURLcode code = curl_easy_perform(curl);
    long status = 0;
    curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &status);
    curl_slist_free_all(headers);
    curl_easy_cleanup(curl);

    // Ollama that is not running is the normal case, not an error to report.
    // On Windows a closed loopback port times out before Winsock refuses it.
    if (keyless && (code == CURLE_COULDNT_CONNECT || code == CURLE_OPERATION_TIMEDOUT)) {
        const std::lock_guard lock(cache_mutex);
        cache[cache_key] = {std::chrono::steady_clock::now() + std::chrono::seconds(30), {}};
        return {};
    }
    if (code != CURLE_OK || status >= 400) {
        if (warning) {
            *warning = code != CURLE_OK ? std::string("Provider model discovery failed: ") + curl_easy_strerror(code)
                                        : "Provider model discovery returned HTTP " + std::to_string(status) + ".";
        }
        return {};
    }
    const json parsed = json::parse(body, nullptr, false);
    if (parsed.is_discarded()) {
        if (warning)
            *warning = "Provider model discovery returned invalid JSON.";
        return {};
    }
    auto models = parse_provider_models(provider, parsed, warning);
    if (!models.empty() && (!warning || warning->empty())) {
        const std::lock_guard lock(cache_mutex);
        // Keep one entry per provider so replaced credentials do not linger.
        for (auto entry = cache.begin(); entry != cache.end();)
            entry = entry->first.rfind(provider + '\n', 0) == 0 ? cache.erase(entry) : std::next(entry);
        // A local server's models change when you pull one; recheck sooner.
        cache[cache_key] = {std::chrono::steady_clock::now() + std::chrono::seconds(keyless ? 30 : 300), models};
    }
    return models;
}

std::vector<RuntimeModelInfo> discover_catalog_models(std::vector<std::string>* warnings) {
    std::vector<std::string> catalog_providers = {"opencode-go", "openrouter", "ollama"};
    const auto added = added_providers();
    for (const auto& provider : added)
        catalog_providers.push_back(provider.id);
    std::vector<std::string> problems(catalog_providers.size());
    std::vector<std::future<std::vector<RuntimeModelInfo>>> pending;
    for (size_t i = 0; i < catalog_providers.size(); ++i)
        pending.push_back(std::async(std::launch::async, [&, i] {
            return discover_provider_models(catalog_providers[i], &problems[i]);
        }));
    std::vector<RuntimeModelInfo> models;
    for (size_t i = 0; i < pending.size(); ++i) {
        auto found = pending[i].get();
        // Models typed by the user come first, listed by the provider or not.
        if (i >= catalog_providers.size() - added.size()) {
            const auto& provider = added[i - (catalog_providers.size() - added.size())];
            std::vector<RuntimeModelInfo> typed;
            for (const auto& model : provider.models) {
                auto route = provider.route(model);
                found.erase(std::remove_if(found.begin(), found.end(),
                                           [&](const auto& other) {
                                               return other.slug == route.slug;
                                           }),
                            found.end());
                typed.push_back(std::move(route));
            }
            found.insert(found.begin(), typed.begin(), typed.end());
        }
        models.insert(models.end(), std::make_move_iterator(found.begin()), std::make_move_iterator(found.end()));
        if (warnings && !problems[i].empty()) {
            const auto definition = find_provider(catalog_providers[i]);
            warnings->push_back((definition ? definition->display_name : catalog_providers[i]) + ": " + problems[i]);
        }
    }
    return models;
}
