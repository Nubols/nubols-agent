#include "agent/provider_factory.hpp"
#include "remote/added_providers.hpp"
#include "remote/model_registry.hpp"

#include "config/config.hpp"
#include "remote/anthropic_source.hpp"
#include "remote/antigravity_source.hpp"
#include "remote/claude_cli_source.hpp"
#include "remote/codex_source.hpp"
#include "remote/curl_source.hpp"
#include "remote/model_catalog.hpp"
#include "remote/openai_source.hpp"
#include "remote/provider_process.hpp"
#include "remote/responses_source.hpp"
#include "runtime/execution/job_budget.hpp"
#include "runtime/execution/run_context.hpp"
#include "session/session_manager.hpp"
#include "tools/registry.hpp"

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <mutex>
#include <string_view>

std::string cloud_cli_token(const std::string& type, const std::atomic<bool>* stop_flag) {
    std::vector<std::string> command;
    if (type == "google-vertex")
        command = {"gcloud", "auth", "application-default", "print-access-token", "--quiet"};
    else if (type == "azure")
        command = {"az",      "account",     "get-access-token", "--scope", "https://ai.azure.com/.default",
                   "--query", "accessToken", "--output",         "tsv",     "--only-show-errors"};
    else
        return {};
    auto token = remote::run_provider_process(std::move(command), "", std::chrono::seconds(15), stop_flag);
    auto end = token.find_last_not_of(" \t\r\n");
    if (end == std::string::npos)
        return {};
    token.resize(end + 1);
    return token.size() < 16384 && std::all_of(token.begin(), token.end(),
                                               [](unsigned char c) {
                                                   return c > 32 && c < 127;
                                               })
               ? token
               : std::string{};
}

namespace {

std::string cloud_token(const std::string& provider, const std::atomic<bool>* stop_flag) {
    auto token = config_get_api_key(provider);
    if (!token.empty())
        return token;
    const char* mode = std::getenv(provider == "azure" ? "AZURE_OPENAI_AUTH_MODE" : "GOOGLE_VERTEX_AUTH_MODE");
    if (mode && std::string_view(mode) == (provider == "azure" ? "cli" : "adc"))
        return cloud_cli_token(provider, stop_flag);
    return {};
}

class UnsupportedProtocolSource final : public EventSource {
    std::string message;
    bool emitted = false;

public:
    explicit UnsupportedProtocolSource(std::string error)
        : message(std::move(error)) {}
    explicit UnsupportedProtocolSource(ProviderProtocol protocol)
        : UnsupportedProtocolSource("Provider protocol '" + provider_protocol_name(protocol) +
                                    "' is recognized but does not have a runtime adapter yet.") {}
    std::optional<Event> next() override {
        if (emitted)
            return std::nullopt;
        emitted = true;
        return Event::error_event(message);
    }
};

} // namespace

std::string effective_provider_for_session(const std::string& session_name) {
    std::string provider = load_config().value("provider", "");
    if (!session_name.empty()) {
        if (auto sess = SessionManager::instance().get(session_name))
            provider = sess->effective_provider();
    }
    return provider;
}

ProviderProtocol effective_protocol_for_session(const std::string& session_name, const std::string& provider, const std::string& url) {
    std::string model = config_get_model();
    if (!session_name.empty()) {
        if (auto session = SessionManager::instance().get(session_name))
            model = session->model.empty() ? session->effective_model() : session->model;
    }
    return resolve_provider_protocol(provider, model, url, config_get_protocol());
}

std::unique_ptr<EventSource> make_provider_source(const std::string& provider, const std::string& url, const json& request,
                                                  std::atomic<bool>* stop_flag) {
    const auto* context = current_run_context();
    if (context && context->job_budget && !context->job_budget->reserve_request())
        return nullptr;
    model_registry_activity();
    auto endpoint = url;
    std::string credential;
    const auto& session_name = current_run_session_name();
    if (provider == "claude-agent") {
        auto model = config_get_model();
        if (const auto session = SessionManager::instance().get(session_name))
            model = session->effective_model();
        return make_claude_cli_source(request, model, stop_flag);
    }
    if (provider == "antigravity") {
        static std::once_flag runner_once;
        std::call_once(runner_once, [] {
            set_antigravity_tool_runner([](const std::string& name, const json& args) -> json {
                auto tool = ToolRegistry::instance().find(name);
                if (!tool)
                    return {{"error", "Unknown tool: " + name}};
                ToolContext tc;
                if (const auto* rc = current_run_context()) {
                    tc.session_name = rc->session_name;
                    tc.run_id = rc->run_id;
                    tc.workspace_root = rc->workspace_root;
                    tc.change_ledger_root = rc->change_ledger_root;
                    tc.working_directory = rc->working_directory;
                    tc.security_mode = rc->security_mode;
                    tc.stop_flag = rc->stop_flag;
                    tc.input_fn = rc->input_fn;
                    tc.auto_accept = rc->auto_accept;
                }
                try {
                    json result = tool->fn(args.is_object() ? args : json::object(), tc);
                    (void)result.dump();
                    return result;
                } catch (const std::exception& error) {
                    return {{"error", "Tool execution failed: " + std::string(error.what())}};
                } catch (...) {
                    return {{"error", "Tool execution failed with an unknown exception"}};
                }
            });
        });
        auto model = config_get_model();
        if (const auto session = SessionManager::instance().get(session_name))
            model = session->effective_model();
        return make_antigravity_source(request, model, stop_flag);
    }
    // Catalog providers route each model to their own endpoint; a config that
    // names only the provider and model must not fall back to the placeholder URL.
    if ((provider == "opencode-go" || provider == "openrouter" || provider == "ollama") &&
        (endpoint.empty() || endpoint == "http://localhost:8000/agent")) {
        auto model = config_get_model();
        if (const auto session = SessionManager::instance().get(session_name))
            model = session->effective_model();
        if (const auto route = infer_provider_model_route(provider, model))
            endpoint = route->url;
    }
    if (provider == "azure" || provider == "google-vertex" || provider == "amazon-bedrock") {
        auto model = config_get_model();
        if (!session_name.empty())
            if (const auto session = SessionManager::instance().get(session_name))
                model = session->effective_model();
        const auto route = infer_provider_model_route(provider, model);
        const auto settings = load_config();
        const auto own_endpoint = settings.value("provider", "") == provider ? config_get_url() : std::string{};
        if (endpoint.empty() || endpoint == "http://localhost:8000/agent")
            endpoint = route ? route->url : std::string{};
        if (endpoint.empty())
            return std::make_unique<UnsupportedProtocolSource>(
                "Configure the cloud provider endpoint or its resource environment variables.");
        if (endpoint != own_endpoint && (!route || endpoint != route->url))
            return std::make_unique<UnsupportedProtocolSource>("Cloud provider credentials require a configured provider endpoint.");
        credential = cloud_token(provider, stop_flag);
        if (credential.empty())
            return std::make_unique<UnsupportedProtocolSource>("Configure a credential for the selected cloud provider.");
    }
    ProviderProtocol protocol;
    if (const auto added = find_added_provider(provider)) {
        auto model = config_get_model();
        if (!session_name.empty())
            if (const auto session = SessionManager::instance().get(session_name))
                model = session->effective_model();
        // Its saved settings decide where the request and its key go, not the
        // address the chat was created with.
        const auto route = infer_provider_model_route(provider, model);
        if (!route)
            return std::make_unique<UnsupportedProtocolSource>("Choose a model from " + added->name + ".");
        endpoint = route->url;
        protocol = route->protocol;
        if (added->auth == "cli") {
            credential = cloud_cli_token(added->type, stop_flag);
            if (credential.empty())
                return std::make_unique<UnsupportedProtocolSource>(
                    added->type == "azure"
                        ? "The Azure CLI gave no token. Run az login, then try again."
                        : "The Google Cloud CLI gave no token. Run gcloud auth application-default login, then try again.");
        }
    } else if (added_provider_removed(provider) && load_config().value("provider", "") != provider) {
        return std::make_unique<UnsupportedProtocolSource>("The provider \"" + provider + "\" was removed. Choose another model.");
    } else {
        protocol = effective_protocol_for_session(session_name, provider, endpoint);
    }
    if (provider == "codex" || provider == "openai-chatgpt")
        return make_chatgpt_source(request, stop_flag);
    switch (protocol) {
    case ProviderProtocol::OpenAIResponses:
        return make_responses_source(endpoint, request, stop_flag, provider, std::move(credential));
    case ProviderProtocol::OpenAIChatCompletions:
        return make_openai_chat_completions_source(endpoint, request, stop_flag, provider, std::move(credential));
    case ProviderProtocol::AnthropicMessages:
        return make_anthropic_messages_source(endpoint, request, stop_flag, provider);
    case ProviderProtocol::InternalSse: {
        json internal = request;
        if (internal.contains("messages"))
            for (auto& message : internal["messages"])
                message.erase("responses_state");
        return make_curl_source(url, internal.dump(), stop_flag);
    }
    case ProviderProtocol::BedrockConverse:
    case ProviderProtocol::BedrockInvoke:
    case ProviderProtocol::GoogleInteractions:
    case ProviderProtocol::GoogleGenerateContent:
        return std::make_unique<UnsupportedProtocolSource>(protocol);
    }
    return make_curl_source(url, request.dump(), stop_flag);
}
