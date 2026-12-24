#include "runtime/configuration/model_picker.hpp"
#include "auth/codex_auth.hpp"
#include "config/agent_md.hpp"
#include "config/config.hpp"
#include "remote/antigravity_source.hpp"
#include "remote/claude_cli_source.hpp"
#include "remote/model_catalog.hpp"
#include "remote/model_registry.hpp"
#include "remote/provider_discovery.hpp"
#include "runtime/configuration/configuration.hpp"
#include "runtime/configuration/configuration_documents.hpp"
#include "session/session.hpp"
#include "session/session_explain.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <future>
#include <mutex>
#include <thread>

namespace nebula::runtime {
namespace {
std::mutex prefetch_mutex;
std::thread prefetch_thread;
std::atomic<bool> prefetch_running{false};
std::chrono::steady_clock::time_point prefetch_started{};

std::string provider_name(const std::string& id) {
    if (id == "claude-agent")
        return "Claude Code";
    if (id == "antigravity")
        return "Antigravity";
    if (const auto definition = find_provider(id))
        return definition->display_name;
    return id;
}

// Discovery sources are independent network/process calls; overlap them.
std::vector<RuntimeModelInfo> discover_models(json& warnings) {
    auto claude_future = std::async(std::launch::async, [] {
        return claude_cli_models(claude_cli_status());
    });
    auto antigravity_future = std::async(std::launch::async, [] {
        return antigravity_models(antigravity_status());
    });
    std::string chatgpt_error;
    auto chatgpt_future = std::async(std::launch::async, [&] {
        return chatgpt_has_credentials() ? chatgpt_list_models(&chatgpt_error) : std::vector<CodexModelInfo>{};
    });
    std::vector<std::string> catalog_warnings;
    auto catalog_future = std::async(std::launch::async, [&] {
        return discover_catalog_models(&catalog_warnings);
    });
    std::vector<RuntimeModelInfo> models = built_in_runtime_models();
    const auto claude = claude_future.get();
    models.insert(models.end(), claude.begin(), claude.end());
    const auto agy = antigravity_future.get();
    models.insert(models.end(), agy.begin(), agy.end());
    for (const auto& model : chatgpt_future.get()) {
        if (auto route = infer_provider_model_route("openai-chatgpt", model.slug)) {
            route->display_name = model.display_name;
            models.push_back(std::move(*route));
        }
    }
    const auto catalog = catalog_future.get();
    models.insert(models.end(), catalog.begin(), catalog.end());
    if (!chatgpt_error.empty())
        warnings.push_back(chatgpt_error);
    // Without any model the list itself says what to do.
    if (!models.empty())
        for (const auto& warning : catalog_warnings)
            warnings.push_back(warning);
    return models;
}
} // namespace

json model_choices(const std::string& chat) {
    const json config = load_config();
    std::string provider = config.value("provider", "");
    if (provider == "codex")
        provider = "openai-chatgpt";
    const std::string current = config_get_model();
    json warnings = json::array(), rows = json::array();
    const auto models = discover_models(warnings);
    if (models.empty())
        return {{"models", rows}, {"warnings", warnings}};
    std::vector<std::pair<std::string, std::string>> names;
    for (const auto& model : models)
        names.emplace_back(model.slug, model.display_name);
    remember_model_names(names);

    const auto active = explain_session(chat);
    const auto& session_effort = active.reasoning_effort.value;
    auto bare = [](const std::string& id, const std::string& source) {
        if (source == "openai-chatgpt" && id.rfind("codex/", 0) == 0)
            return id.substr(6);
        return !source.empty() && id.rfind(source + "/", 0) == 0 ? id.substr(source.size() + 1) : id;
    };
    const auto active_id = bare(active.model.value, active.provider.value);
    auto append = [&](const std::string& name, const std::string& provider_id, const std::string& url, const std::string& model,
                      bool is_default, const std::vector<std::string>& discovered_efforts = {}) {
        const auto& efforts = discovered_efforts.empty() ? reasoning_efforts_for(model) : discovered_efforts;
        std::string effort = session_effort;
        if (!efforts.empty() && std::find(efforts.begin(), efforts.end(), effort) == efforts.end())
            effort = efforts.front();
        rows.push_back({{"name", name},
                        {"provider", provider_id},
                        {"provider_name", provider_name(provider_id)},
                        {"url", url},
                        {"model", model},
                        {"efforts", efforts},
                        {"effort", effort},
                        {"default", is_default},
                        {"current", provider_id == active.provider.value && bare(model, provider_id) == active_id}});
    };
    const auto default_slug = provider == "openai-chatgpt" && current.rfind("codex/", 0) == 0 ? current.substr(6) : current;
    auto is_default_model = [&](const RuntimeModelInfo& model) {
        return model.provider == provider && (model.slug == default_slug || model.slug == provider + "/" + default_slug);
    };
    if (!current.empty()) {
        const auto model = std::find_if(models.begin(), models.end(), is_default_model);
        append(model != models.end() && !model->display_name.empty() ? model->display_name : current, provider,
               config.value("url", ""), current, true, model != models.end() ? model->reasoning_efforts : std::vector<std::string>{});
    }
    for (const auto& model : models)
        if (!is_default_model(model))
            append(model.display_name.empty() ? model.slug : model.display_name, model.provider, model.url, model.slug, false,
                   model.reasoning_efforts);
    return {{"models", rows},
            {"warnings", warnings},
            {"default_effort", configuration_defaults().at("reasoning_effort")},
            {"current_effort", session_effort},
            {"inherits_model", active.model.source == "config"},
            {"inherits_effort", active.reasoning_effort.source == "config"}};
}

DefaultModelSaved save_default_model(const std::string& provider, const std::string& url, const std::string& model,
                                     const std::string& effort) {
    // The endpoint stays in config.json; model and effort go on the Default agent.
    update_config([&](json& config) {
        config["provider"] = provider;
        config["url"] = url;
        // The discovered route supplies its own protocol.
        config.erase("protocol");
    });
    update_default_agent([&](AgentDef& agent) {
        agent.model = model;
        if (!effort.empty())
            agent.reasoning_effort = effort;
    });
    if (provider == "antigravity")
        antigravity_prewarm();
    if (load_config().value("provider", "") != provider)
        return {false, "This project's configuration still takes precedence."};
    if (const char* env = std::getenv("NUBOLS_MODEL"); env && *env && model != env)
        return {true, "Saved. NUBOLS_MODEL is set in the environment and still overrides the saved default."};
    return {};
}

void prefetch_models() {
    // The sources cache for 5 minutes; refresh a little before that.
    const std::lock_guard lock(prefetch_mutex);
    const auto now = std::chrono::steady_clock::now();
    if (prefetch_running.load() ||
        (prefetch_started != std::chrono::steady_clock::time_point{} && now - prefetch_started < std::chrono::minutes(4)))
        return;
    if (prefetch_thread.joinable())
        prefetch_thread.join();
    prefetch_started = now;
    prefetch_running = true;
    prefetch_thread = std::thread([] {
        try {
            if (load_config().value("provider", "") == "antigravity")
                antigravity_prewarm();
            auto claude = std::async(std::launch::async, [] {
                return claude_cli_models(claude_cli_status());
            });
            auto antigravity = std::async(std::launch::async, [] {
                return antigravity_models(antigravity_status());
            });
            auto chatgpt = std::async(std::launch::async, [] {
                return chatgpt_has_credentials() ? chatgpt_list_models(nullptr) : std::vector<CodexModelInfo>{};
            });
            discover_catalog_models(nullptr);
            (void)claude.get();
            (void)chatgpt.get();
        } catch (...) {
        }
        prefetch_running = false;
    });
}

void stop_model_prefetch() {
    const std::lock_guard lock(prefetch_mutex);
    if (prefetch_thread.joinable())
        prefetch_thread.join();
}

} // namespace nebula::runtime
