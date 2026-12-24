#include "remote/model_catalog.hpp"
#include "platform/tls.hpp"
#include "remote/added_providers.hpp"
#include "remote/model_registry.hpp"

#include "util/json.hpp"

#include <curl/curl.h>

#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <map>
#include <mutex>
#include <sstream>

// OpenCode Go gateway base URL. Defaults to the public zen/go API; a mirror
// or proxy can override it without recompiling.
static std::string base_url_from(const char* variable, const char* fallback) {
    const char* configured = std::getenv(variable);
    std::string base = configured && *configured ? configured : fallback;
    while (!base.empty() && base.back() == '/')
        base.pop_back();
    return base;
}

std::string openrouter_base_url() {
    return base_url_from("NUBOLS_OPENROUTER_BASE_URL", "https://openrouter.ai/api/v1");
}

std::string ollama_base_url() {
    return base_url_from("NUBOLS_OLLAMA_BASE_URL", "http://localhost:11434/v1");
}

std::string opencode_go_base_url() {
    const char* env = std::getenv("NUBOLS_OPENCODE_GO_BASE_URL");
    if (env && *env)
        return env;
    return "https://opencode.ai/zen/go/v1";
}

namespace {
std::string env_value(std::initializer_list<const char*> names) {
    for (const auto* name : names)
        if (const auto* value = std::getenv(name); value && *value)
            return value;
    return {};
}

bool resource_name(const std::string& text) {
    return !text.empty() && std::all_of(text.begin(), text.end(), [](unsigned char c) {
        return (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-';
    });
}
} // namespace

const std::vector<ProviderDefinition>& built_in_providers() {
    static const std::vector<ProviderDefinition> providers = {
        {"openai-chatgpt", "ChatGPT plan", ProviderAuthType::ChatGptOAuth, "", ""},
        {"opencode-go", "OpenCode Go", ProviderAuthType::Bearer, "https://opencode.ai/zen/go/v1/models", "NUBOLS_OPENCODE_GO_API_KEY"},
        {"azure", "Azure OpenAI", ProviderAuthType::Bearer, "", "AZURE_OPENAI_API_KEY"},
        {"google-vertex", "Vertex AI", ProviderAuthType::Bearer, "", "GOOGLE_VERTEX_ACCESS_TOKEN"},
        {"amazon-bedrock", "Amazon Bedrock", ProviderAuthType::Bearer, "", "AWS_BEARER_TOKEN_BEDROCK"},
        // Discovery URLs follow openrouter_base_url() and ollama_base_url().
        {"openrouter", "OpenRouter", ProviderAuthType::Bearer, "https://openrouter.ai/api/v1/models", "NUBOLS_OPENROUTER_API_KEY"},
        {"ollama", "Ollama", ProviderAuthType::None, "http://localhost:11434/v1/models", ""},
    };
    return providers;
}

std::optional<ProviderDefinition> find_provider(const std::string& id) {
    for (const auto& provider : built_in_providers())
        if (provider.id == id)
            return provider;
    if (const auto added = find_added_provider(id))
        return ProviderDefinition{id, added->name, added->auth_type(), added->lists_models() ? added->base_url() + "/models" : "", ""};
    return std::nullopt;
}

const std::vector<RuntimeModelInfo>& built_in_runtime_models() {
    static const std::vector<RuntimeModelInfo> models;
    return models;
}

std::optional<RuntimeModelInfo> find_runtime_model(const std::string& slug) {
    if (auto model = find_built_in_runtime_model(slug))
        return model;
    const auto slash = slug.find('/');
    if (slash != std::string::npos)
        return infer_provider_model_route(slug.substr(0, slash), slug.substr(slash + 1));
    return std::nullopt;
}

std::optional<RuntimeModelInfo> infer_provider_model_route(const std::string& provider, const std::string& raw_model_id) {
    const std::string prefix = provider + "/";
    const std::string model_id = raw_model_id.rfind(prefix, 0) == 0 ? raw_model_id.substr(prefix.size()) : raw_model_id;
    if (model_id.empty())
        return std::nullopt;

    if (provider == "claude-agent")
        return RuntimeModelInfo{prefix + model_id, model_id, "Local Claude Code", provider, "", ProviderProtocol::InternalSse, {}};
    if (provider == "antigravity")
        return RuntimeModelInfo{prefix + model_id, model_id, "Antigravity", provider, "", ProviderProtocol::InternalSse, {}};
    if (provider == "codex")
        return infer_provider_model_route("openai-chatgpt", model_id);
    if (provider == "openai-chatgpt")
        return RuntimeModelInfo{prefix + model_id,
                                model_id,
                                "ChatGPT plan",
                                provider,
                                "https://api.openai.com/v1/responses",
                                ProviderProtocol::OpenAIResponses,
                                {}};
    if (provider == "azure") {
        const auto resource = env_value({"AZURE_RESOURCE_NAME", "AZURE_COGNITIVE_SERVICES_RESOURCE_NAME"});
        if (!resource_name(resource))
            return RuntimeModelInfo{
                prefix + model_id, model_id, "Azure OpenAI deployment", provider, "", ProviderProtocol::OpenAIResponses, {}};
        return RuntimeModelInfo{prefix + model_id,
                                model_id,
                                "Azure OpenAI deployment",
                                provider,
                                "https://" + resource + ".openai.azure.com/openai/v1/responses",
                                ProviderProtocol::OpenAIResponses,
                                {}};
    }
    if (provider == "google-vertex") {
        const auto project = env_value({"GOOGLE_VERTEX_PROJECT", "GOOGLE_CLOUD_PROJECT", "GCP_PROJECT", "GCLOUD_PROJECT"});
        auto location = env_value({"GOOGLE_VERTEX_LOCATION", "GOOGLE_CLOUD_LOCATION", "VERTEX_LOCATION"});
        if (location.empty())
            location = "global";
        if (!resource_name(project) || !resource_name(location))
            return RuntimeModelInfo{
                prefix + model_id, model_id, "Vertex AI model", provider, "", ProviderProtocol::OpenAIChatCompletions, {}};
        const auto host = location == "global" ? std::string("aiplatform.googleapis.com") : location + "-aiplatform.googleapis.com";
        return RuntimeModelInfo{prefix + model_id,
                                model_id,
                                "Vertex AI model",
                                provider,
                                "https://" + host + "/v1/projects/" + project + "/locations/" + location +
                                    "/endpoints/openapi/chat/completions",
                                ProviderProtocol::OpenAIChatCompletions,
                                {}};
    }
    if (provider == "amazon-bedrock") {
        const auto region = env_value({"AWS_REGION", "AWS_DEFAULT_REGION"});
        if (!resource_name(region))
            return RuntimeModelInfo{
                prefix + model_id, model_id, "Amazon Bedrock Mantle model", provider, "", ProviderProtocol::OpenAIChatCompletions, {}};
        return RuntimeModelInfo{prefix + model_id,
                                model_id,
                                "Amazon Bedrock Mantle model",
                                provider,
                                "https://bedrock-mantle." + region + ".api.aws/v1/chat/completions",
                                ProviderProtocol::OpenAIChatCompletions,
                                {}};
    }
    // OpenRouter and Ollama serve every model through Chat Completions.
    if (provider == "openrouter")
        return RuntimeModelInfo{prefix + model_id,
                                model_id,
                                "OpenRouter",
                                provider,
                                openrouter_base_url() + "/chat/completions",
                                ProviderProtocol::OpenAIChatCompletions,
                                {}};
    if (provider == "ollama")
        return RuntimeModelInfo{prefix + model_id,
                                model_id,
                                "Ollama",
                                provider,
                                ollama_base_url() + "/chat/completions",
                                ProviderProtocol::OpenAIChatCompletions,
                                {}};
    if (provider != "opencode-go") {
        const auto added = find_added_provider(provider);
        return added ? std::optional(added->route(model_id)) : std::nullopt;
    }
    const std::string base = opencode_go_base_url();
    ProviderProtocol protocol = ProviderProtocol::OpenAIChatCompletions;
    std::string endpoint = base + "/chat/completions";
    // Endpoint families follow the published OpenCode Go catalog:
    //   responses       gpt-*, grok-*, muse-spark-*
    //   messages        minimax-*, qwen*
    //   chat/completions everything else (kimi-*, glm-*, deepseek-*, ...)
    if (model_id.rfind("gpt-", 0) == 0 || model_id.rfind("grok-", 0) == 0 || model_id.rfind("muse-spark-", 0) == 0) {
        protocol = ProviderProtocol::OpenAIResponses;
        endpoint = base + "/responses";
    } else if (model_id.rfind("minimax-", 0) == 0 || model_id.rfind("qwen", 0) == 0) {
        protocol = ProviderProtocol::AnthropicMessages;
        endpoint = base + "/messages";
    }
    return RuntimeModelInfo{
        prefix + model_id, model_id, "OpenCode Go", provider, endpoint, protocol, reasoning_efforts_for(model_id),
    };
}

const std::vector<std::string>& reasoning_efforts_for(const std::string& model_id) {
    struct Entry {
        const char* model;
        const std::vector<std::string> efforts;
    };
    // Verbatim reasoning effort options, keyed by bare model id. Codex entries
    // mirror the ChatGPT 5.x family; OpenCode Go entries mirror the models.dev
    // "opencode-go" provider catalog for the zen/go gateway.
    static const std::vector<Entry> kCatalog = {
        // Codex (wham) reasoning_effort values.
        {"gpt-5.6-sol", {"none", "low", "medium", "high", "xhigh", "max"}},
        {"gpt-5.6-terra", {"none", "low", "medium", "high", "xhigh", "max"}},
        {"gpt-5.6-luna", {"none", "low", "medium", "high", "xhigh", "max"}},
        {"gpt-5.5", {"none", "low", "medium", "high", "xhigh"}},
        {"gpt-5.4", {"none", "low", "medium", "high", "xhigh"}},
        {"gpt-5.4-mini", {"none", "low", "medium", "high", "xhigh"}},
        // OpenCode Go zen/go catalog reasoning effort values.
        {"kimi-k3", {"max"}},
        {"glm-5.2", {"high", "max"}},
        {"glm-5.3", {"low", "high", "max"}},
        {"deepseek-v4-pro", {"high", "max"}},
        {"deepseek-v4-flash", {"low", "high", "max"}},
        {"hy3", {"none", "low", "high"}},
        {"grok-4.5", {"low", "medium", "high"}},
        {"muse-spark-1.2", {"minimal", "low", "medium", "high", "xhigh"}},
        {"muse-spark-1.2-contributor", {"minimal", "low", "medium", "high", "xhigh"}},
    };
    static const std::vector<std::string> kDefault = {"low", "medium", "high", "xhigh"};
    for (const auto& entry : kCatalog) {
        if (model_id == entry.model)
            return entry.efforts;
    }
    return kDefault;
}

bool valid_reasoning_effort(const std::string& effort) {
    return effort == "none" || effort == "minimal" || effort == "low" || effort == "medium" || effort == "high" || effort == "xhigh" ||
           effort == "max";
}

std::optional<RuntimeModelInfo> find_built_in_runtime_model(const std::string& slug) {
    for (const auto& model : built_in_runtime_models()) {
        if (model.slug == slug)
            return model;
    }
    return std::nullopt;
}

RuntimeModelInfo resolve_runtime_model(const std::string& slug) {
    if (auto built_in = find_built_in_runtime_model(slug))
        return *built_in;
    if (auto route = find_runtime_model(slug))
        return *route;

    return {
        slug,
        slug,
        "",
        "openai-chatgpt",
        "https://api.openai.com/v1/responses",
        ProviderProtocol::OpenAIResponses,
        reasoning_efforts_for(slug),
    };
}

namespace {
std::mutex context_mutex;
std::map<std::string, int> context_windows;
std::string context_key(const std::string& provider, std::string model) {
    const std::string prefix = provider + "/";
    if (model.rfind(prefix, 0) == 0)
        model.erase(0, prefix.size());
    return provider + "/" + model;
}
} // namespace
void record_model_context_window(const std::string& provider, const std::string& model, int tokens) {
    if (tokens <= 0 || model.empty())
        return;
    {
        std::lock_guard<std::mutex> lock(context_mutex);
        context_windows[context_key(provider, model)] = tokens;
    }
    // Keep reported windows across restarts so /context is right before the first reply.
    remember_context_window(provider, model, tokens);
}

// A window the provider reported (this process, then remembered from earlier
// runs) wins over the models.dev registry. 0 means unknown: callers fall back
// to the configured or default limit. docs/models.md#context-windows
namespace {

size_t append_body(char* data, size_t size, size_t count, void* target) {
    static_cast<std::string*>(target)->append(data, size * count);
    return size * count;
}

// Ollama serves num_ctx tokens: the model's Modelfile setting, else the
// server's OLLAMA_CONTEXT_LENGTH. Its OpenAI-compatible API never reports
// either, so read the model's settings from /api/show (cached per model).
struct OllamaWindow {
    int served = 0;  // num_ctx from the model's parameters
    int maximum = 0; // the model's trained context length
};

OllamaWindow ollama_window(const std::string& model) {
    static std::mutex mutex;
    static std::map<std::string, std::pair<std::chrono::steady_clock::time_point, OllamaWindow>> cache;
    std::string base = ollama_base_url();
    if (base.size() >= 3 && base.compare(base.size() - 3, 3, "/v1") == 0)
        base.erase(base.size() - 3);
    const std::string key = base + "\n" + model;
    {
        const std::lock_guard lock(mutex);
        if (const auto found = cache.find(key); found != cache.end() && std::chrono::steady_clock::now() < found->second.first)
            return found->second.second;
    }
    OllamaWindow window;
    if (CURL* curl = curl_easy_init()) {
        nebula::platform::configure_curl_tls(curl);
        std::string body;
        const std::string url = base + "/api/show";
        const std::string payload = nebula::Json{{"model", model}}.dump();
        struct curl_slist* headers = curl_slist_append(nullptr, "Content-Type: application/json");
        curl_easy_setopt(curl, CURLOPT_URL, url.c_str());
        curl_easy_setopt(curl, CURLOPT_HTTPHEADER, headers);
        curl_easy_setopt(curl, CURLOPT_POSTFIELDS, payload.c_str());
        curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, append_body);
        curl_easy_setopt(curl, CURLOPT_WRITEDATA, &body);
        curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT_MS, 1000L);
        curl_easy_setopt(curl, CURLOPT_TIMEOUT_MS, 3000L);
        curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);
        long status = 0;
        if (curl_easy_perform(curl) == CURLE_OK && curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &status) == CURLE_OK &&
            status == 200) {
            const auto shown = nebula::Json::parse(body, nullptr, false);
            if (shown.is_object()) {
                std::istringstream parameters(shown.value("parameters", std::string()));
                std::string name;
                long long value = 0;
                while (parameters >> name) {
                    if (name == "num_ctx" && parameters >> value && value > 0 && value < INT32_MAX)
                        window.served = static_cast<int>(value);
                    std::getline(parameters, name);
                }
                const auto info = shown.value("model_info", nebula::Json::object());
                for (const auto& [field, entry] : info.items()) {
                    const std::string suffix = ".context_length";
                    if (field.size() > suffix.size() && field.compare(field.size() - suffix.size(), suffix.size(), suffix) == 0 &&
                        entry.is_number_integer() && entry.get<long long>() > 0 && entry.get<long long>() < INT32_MAX)
                        window.maximum = entry.get<int>();
                }
            }
        }
        curl_slist_free_all(headers);
        curl_easy_cleanup(curl);
    }
    const std::lock_guard lock(mutex);
    cache[key] = {std::chrono::steady_clock::now() + std::chrono::seconds(window.served || window.maximum ? 300 : 30), window};
    return window;
}

} // namespace

ContextWindowInfo model_context_window_details(const std::string& provider, const std::string& model) {
    const auto added = find_added_provider(provider);
    if (added && added->context_window > 0)
        return {added->context_window, "provider settings"};
    {
        std::lock_guard<std::mutex> lock(context_mutex);
        const auto found = context_windows.find(context_key(provider, model));
        if (found != context_windows.end())
            return {found->second, "provider"};
    }
    if (const int remembered = remembered_context_window(provider, model); remembered > 0)
        return {remembered, "provider"};
    // Claude Code's 1M-context selectors end in [1m].
    if (provider == "claude-agent" && model.size() > 4 && model.compare(model.size() - 4, 4, "[1m]") == 0)
        return {1000000, "provider"};
    if (provider == "ollama") {
        const auto window = ollama_window(model);
        if (window.served > 0)
            return {window.served, "ollama num_ctx"};
        // Without num_ctx the server's OLLAMA_CONTEXT_LENGTH applies. When
        // Ollama runs here, its environment is likely ours.
        if (const char* length = std::getenv("OLLAMA_CONTEXT_LENGTH"); length && std::atoi(length) > 0)
            return {std::atoi(length), "OLLAMA_CONTEXT_LENGTH"};
        if (window.maximum > 0)
            return {window.maximum, "ollama model maximum"};
    }
    if (const auto limits = registry_model_limits(added ? added->type : provider, model))
        return {limits->context, "models.dev"};
    return {};
}

int model_context_window(const std::string& provider, const std::string& model) {
    return model_context_window_details(provider, model).tokens;
}

std::string connection_error(const std::string& url, int code) {
    if (code != CURLE_COULDNT_CONNECT && code != CURLE_COULDNT_RESOLVE_HOST)
        return std::string("curl: ") + curl_easy_strerror(static_cast<CURLcode>(code));
    if (const auto base = ollama_base_url(); url.rfind(base + "/", 0) == 0)
        return "Ollama is not running at " + base + ". Start Ollama, or choose another model.";
    for (const auto& provider : added_providers())
        if (provider.type == "custom" && url.rfind(provider.base_url() + "/", 0) == 0)
            return provider.name + " is not answering at " + provider.base_url() + ". Start it, or choose another model.";
    const auto scheme = url.find("://");
    const auto host = scheme == std::string::npos ? url : url.substr(scheme + 3, url.find('/', scheme + 3) - scheme - 3);
    for (const char* local : {"localhost", "127.", "[::1]", "0.0.0.0"})
        if (host.rfind(local, 0) == 0)
            return "Nothing is answering at " + host + ". Start the model server, or choose another model.";
    return "Could not reach " + host + ". Check the internet connection, then try again.";
}
