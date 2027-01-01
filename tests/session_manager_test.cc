#include "agent/context.hpp"
#include "agent/subagent.hpp"
#include "config/config.hpp"
#include "remote/tool_protocol.hpp"
#include "runtime/configuration/configuration.hpp"
#include "runtime/execution/background_events.hpp"
#include "runtime/execution/hook_order.hpp"
#include "runtime/execution/run_registry.hpp"
#include "runtime/execution/session_notices.hpp"
#include "session/chat_title.hpp"
#include "session/pending_input.hpp"
#include "session/session.hpp"
#include "session/session_explain.hpp"
#include "session/session_manager.hpp"
#include "tui/background_view.hpp"
#include "tui/context_view.hpp"

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <set>
#include <sstream>
#include <string>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>
#include <vector>

namespace {

void require(bool condition, const std::string& message) {
    if (condition)
        return;
    std::cerr << "FAIL: " << message << "\n";
    std::exit(1);
}

class TempHome {
public:
    TempHome() {
        char pattern[] = "/tmp/nubols-session-manager-test-XXXXXX";
        char* created = mkdtemp(pattern);
        require(created != nullptr, "create temporary HOME");
        path_ = created;
        require(setenv("HOME", path_.c_str(), 1) == 0, "set temporary HOME");
        std::filesystem::current_path(path_);
    }

    ~TempHome() {
        std::error_code ec;
        std::filesystem::remove_all(path_, ec);
    }

private:
    std::filesystem::path path_;
};

} // namespace

int main() {
    TempHome home;
    {
        const auto base = std::filesystem::current_path();
        std::filesystem::create_directories("identity/repo/src");
        std::filesystem::create_directories("identity/repo/.git");
        std::filesystem::create_directories("identity/repo/src/.nubols");
        require(discover_project_root((base / "identity/repo/src").string()) == (base / "identity/repo/src").string(),
                "nearest project marker wins");
        require(discover_project_root((base / "identity/repo").string()) == (base / "identity/repo").string(), "Git root detected");
        save_chat("identity-new", json::array());
        const auto location = session_location("identity-new");
        require(location.known && location.available && location.cwd == base.string(),
                "new chats persist absolute directory identity");
        require(location.project_root == discover_project_root(base.string()), "new chats persist their project root");
        const auto before = load_session_cwd("identity-new");
        std::filesystem::current_path("identity/repo");
        require(load_session_cwd("identity-new") == before, "absolute session cwd is independent of launch directory");
        std::filesystem::current_path(base);
        require(!session_belongs_to_project(location, base.string() + "-other"),
                "project filtering uses path components, not string prefixes");
        delete_chat("identity-new");
    }

    {
        auto owner = chat_mutex("lock-lifetime");
        std::weak_ptr<std::mutex> weak = owner;
        require(chat_mutex("lock-lifetime") == owner, "concurrent owners share one mutex");
        owner.reset();
        require(weak.expired() && chat_mutex_registry_size() == 0, "last owner releases mutex and registry key");
        {
            ChatLock first("lock-first");
            ChatLock second("lock-second");
            first = std::move(second);
            require(chat_mutex_registry_size() == 1, "moving a ChatLock unlocks before dropping its previous owner");
        }
        for (int i = 0; i < 10000; ++i) {
            ChatLock lock("churn-" + std::to_string(i));
        }
        require(chat_mutex_registry_size() == 0, "mutex registry does not retain churned IDs");
        int mutations = 0;
        std::vector<std::thread> contenders;
        for (int i = 0; i < 16; ++i)
            contenders.emplace_back([&] {
                for (int j = 0; j < 1000; ++j) {
                    ChatLock lock("contended-lifetime");
                    ++mutations;
                }
            });
        for (auto& contender : contenders)
            contender.join();
        require(mutations == 16000 && chat_mutex_registry_size() == 0,
                "weak mutex ownership preserves exclusion through concurrent renewal and cleanup");
    }
    SessionManager& sessions = SessionManager::instance();
    {
        std::atomic<bool> retired{true};
        require(!sessions.event_bus("deleted-hook", &retired), "retired queued hook cannot recreate a deleted event bus");
        require(sessions.resource_snapshot()["event_buses"] == 0, "rejected hook announcement retains no bus");
    }

    {
        const std::string chat = "peer-settings-refresh";
        save_session_runtime(chat, "openai", "http://initial", "initial-model", "medium");
        sessions.get_or_create(chat);
        sessions.set_runtime(chat, "openai", "http://local", "local-only-model", "medium");
        save_session_usage(chat, {{"input_tokens", 10}}, 1);
        require(sessions.get(chat)->model == "local-only-model", "usage-only writes do not reset intentional in-memory overrides");
        const auto child = fork();
        require(child >= 0, "fork a peer settings writer");
        if (child == 0) {
            save_session_reasoning_effort(chat, "high");
            save_session_numeric_settings(chat, {{"conversation_screen", true}, {"token_budget_tokens", 2500000}});
            save_session_filters(chat, {"peer-skill"}, {"peer-mcp"}, true, true);
            save_session_loaded_mcps(chat, {"peer-mcp"});
            std::string peer_cwd, peer_error;
            if (!save_session_cwd(chat, "identity/repo", peer_cwd, peer_error))
                _exit(1);
            save_session_agent(chat, "", "---\nsecurity_mode: sandbox\n---\nPeer profile");
            _exit(0);
        }
        int status = 0;
        waitpid(child, &status, 0);
        require(WIFEXITED(status) && WEXITSTATUS(status) == 0, "peer settings saved");
        auto fresh = sessions.get_or_create(chat);
        require(fresh.model == "local-only-model" && fresh.reasoning_effort == "high" && fresh.conversation_screen == true &&
                    fresh.token_budget_tokens == 2500000,
                "peer runtime changes become effective without resetting unchanged overrides");
        require(fresh.selected_skills == std::optional<std::vector<std::string>>({{"peer-skill"}}) &&
                    fresh.selected_mcps == std::optional<std::vector<std::string>>({{"peer-mcp"}}) && fresh.agent &&
                    fresh.agent->prompt == "Peer profile" && fresh.security_mode == SecurityMode::Sandbox,
                "peer filters and inline agent/security refresh on the next session access");
        require(fresh.loaded_mcps == std::vector<std::string>{"peer-mcp"} &&
                    fresh.cwd == std::filesystem::canonical("identity/repo").string() && fresh.cwd_updated_at_ms > 0,
                "peer loaded MCPs and cwd refresh without a local setter");
        save_session_model_selection(chat, "mock", "http://peer", "peer-model");
        fresh = sessions.get(chat).value();
        require(fresh.model == "peer-model" && fresh.url == "http://peer" && fresh.reasoning_effort == "high",
                "peer model change refreshes independently of effort");
        save_session_reasoning_effort(chat, "");
        save_session_agent(chat, "", "");
        save_session_filters(chat, {}, {}, false, false);
        fresh = sessions.get(chat).value();
        require(fresh.reasoning_effort.empty() && fresh.default_profile && !fresh.selected_skills && !fresh.selected_mcps &&
                    fresh.security_mode == SecurityMode::Default,
                "removed peer settings restore inheritance without restarting");
        const auto profile = std::filesystem::path(std::getenv("HOME")) / ".nubols/agents/peer-profile.md";
        std::filesystem::create_directories(profile.parent_path());
        std::ofstream(profile) << "---\nmodel: profile-model\n---\nSaved named profile";
        save_session_agent(chat, "peer-profile", "");
        fresh = sessions.get(chat).value();
        require(fresh.agent && fresh.agent->name == "peer-profile" && fresh.agent->model == "profile-model",
                "peer named agent selection refreshes without restarting");
        save_session_security_mode(chat, SecurityMode::Full);
        require(sessions.get(chat)->security_mode == SecurityMode::Full, "peer explicit security mode refreshes");
        sessions.remove(chat);
        fresh = sessions.get_or_create(chat);
        require(fresh.agent && fresh.agent->name == "peer-profile" && fresh.security_mode == SecurityMode::Full,
                "newly loaded sessions restore their saved named profile");
        sessions.remove(chat);
        delete_chat(chat);
        std::filesystem::remove(profile);
    }

    {
        const auto transient = new_transient_chat_id();
        sessions.get_or_create(transient);
        save_session_numeric_settings(transient, {{"token_budget_tokens", 2500000}, {"conversation_screen", true}});
        create_chat_snapshot("promoted-cache", json::array(), json::object(), transient);
        sessions.rename(transient, "promoted-cache");
        discard_transient_session_state(transient);
        auto promoted = sessions.get("promoted-cache");
        require(promoted && promoted->conversation_screen == true && promoted->token_budget_tokens == 2500000,
                "promoted cache resolves numeric state copied from transient storage");
        sessions.remove("promoted-cache");
        delete_chat("promoted-cache");
    }

    const json context_messages = json::array({{{"role", "user"}, {"content", "abcdefgh"}}});
    const json context = context_snapshot("context-unmeasured", context_messages);
    require(context.value("unit", "") == "tokens" && context.value("limit", 0) == 300000 &&
                context.value("auto_compact_threshold", 0) == 250000 && context.value("used", -1) > 2 &&
                context.value("estimated", false) && context.value("limit_estimated", false),
            "unmeasured context uses estimated tokens with the model-aware default");
    {
        json detached = context;
        detached["session_known"] = true;
        detached["model"] = "snapshot-only-model";
        detached["ledger"] = {{"requests", 3LL}, {"success", 1LL}, {"error", 1LL}, {"cancelled", 1LL}};
        std::ostringstream view;
        auto* previous = std::cout.rdbuf(view.rdbuf());
        tui::render_context(detached);
        std::cout.rdbuf(previous);
        require(view.str().find("snapshot-only-model") != std::string::npos && view.str().find("3 requests") != std::string::npos,
                "context presentation uses supplied facts without rereading the session");
        save_session_usage("normalized-context", {{"input_tokens", 120}, {"output_tokens", 30}}, 1);
        const auto normalized = context_snapshot("normalized-context", context_messages);
        require(!normalized.value("estimated", true) && normalized.value("used", 0LL) == 150 &&
                    normalized["measurement"].value("input", 0LL) == 120 && normalized["ledger"].value("success", 0LL) == 1,
                "context facts normalize token aliases and ledger status");
        const auto stale = context_snapshot("normalized-context", json::array());
        require(stale.value("estimated", false) && stale["measurement"].value("total", 0LL) == 150,
                "context facts preserve last measurement while marking stale context estimated");
    }
    AgentDef auto_compact_agent;
    auto_compact_agent.auto_summarize = true;
    sessions.get_or_create("context-auto-compact", auto_compact_agent);
    const json auto_context = context_snapshot("context-auto-compact", context_messages);
    require(auto_context.value("auto_summarize", false) && auto_context.value("limit", 0) == 300000 &&
                auto_context.value("auto_compact_threshold", 0) == 250000,
            "enabled auto-compaction keeps the model-aware window and reserved input trigger separate");
    {
        ScopedActiveChat active("context-auto-compact");
        std::ostringstream marked_context;
        auto* previous = std::cout.rdbuf(marked_context.rdbuf());
        tui::render_context(context_snapshot(active_chat(), context_messages));
        std::cout.rdbuf(previous);
        require(marked_context.str().find("Auto-compact at") != std::string::npos &&
                    marked_context.str().find("250,000 tokens") != std::string::npos &&
                    marked_context.str().find("\xe2\x94\x82") != std::string::npos,
                "TUI context bar marks the enabled auto-compaction threshold");
    }
    auto_compact_agent.context_limit = 42000;
    sessions.set_agent("context-auto-compact", auto_compact_agent);
    const json override_context = context_snapshot("context-auto-compact", context_messages);
    require(override_context.value("limit", 0) == 42000 &&
                override_context.value("auto_compact_threshold", 0) < override_context.value("input_limit", 0),
            "explicit context_limit reserves generation and safety space");
    std::ostringstream context_output;
    auto* previous_output = std::cout.rdbuf(context_output.rdbuf());
    tui::render_context(context_snapshot(active_chat(), context_messages));
    std::cout.rdbuf(previous_output);
    require(context_output.str().find("300,000 tokens") != std::string::npos && context_output.str().find("~") != std::string::npos,
            "TUI context bar labels the model-aware token estimate");

    {
        Session inherited;
        AgentDef profile;
        profile.model = "opencode-go/deepseek-v4-pro";
        inherited.agent = profile;
        inherited.default_profile = true;
        require(inherited.effective_provider() == "opencode-go", "inherited agent model also selects its provider");
        require(inherited.effective_url() == "https://opencode.ai/zen/go/v1/chat/completions",
                "inherited agent model does not use the localhost fallback");
        require(inherited.effective_model() == "deepseek-v4-pro", "inherited model strips its resolved provider prefix");
        inherited.provider = "custom";
        inherited.url = "http://127.0.0.1:9999/custom";
        inherited.model = "custom-model";
        require(inherited.effective_provider() == "custom" && inherited.effective_url() == "http://127.0.0.1:9999/custom" &&
                    inherited.effective_model() == "custom-model",
                "explicit session routing overrides the agent profile");
    }

    require(setenv("NUBOLS_API_KEY", "generic-key", 1) == 0, "set generic provider key");
    require(config_get_api_key("openai") == "generic-key", "other OpenAI-compatible providers retain the generic key");
    unsetenv("NUBOLS_API_KEY");

    {
        const auto transient_config = new_transient_chat_id();
        save_session_auto_compact(transient_config, false);
        save_session_hooks_paused(transient_config, true);
        require(!load_session_runtime(transient_config).value("auto_compact", true) && load_session_hooks_paused(transient_config),
                "new chat config stays in memory before first save");
        save_chat("config-persistence-test", json::array());
        transfer_session_usage(transient_config, "config-persistence-test");
        require(!SessionManager::instance().get_or_create("config-persistence-test").auto_compact.value_or(true),
                "auto-compact override survives session promotion");
        require(load_session_hooks_paused("config-persistence-test"), "hook pause survives session promotion");
        SessionManager::instance().remove("config-persistence-test");
        require(!SessionManager::instance().get_or_create("config-persistence-test").auto_compact.value_or(true),
                "auto-compact override survives reload");
        delete_chat("config-persistence-test");
        SessionManager::instance().remove("config-persistence-test");
    }

    require(local_chat_title("Please investigate why Kimi chat naming is currently failing") ==
                "Please_investigate_why_Kimi_chat_naming",
            "local title fallback keeps the first six meaningful words");

    require(sanitize_chat_title("  ReadHTTPServer  ") == "ReadHTTPServer", "generated names preserve capitalization and acronyms");
    require(sanitize_chat_title("'README.md: Fix / CAPS & Spaces.'") == "README.md%3A_Fix_%2F_CAPS_&_Spaces",
            "generated names preserve dots and encode unsafe punctuation");
    require(sanitize_chat_title("CON") == "Chat_CON", "generated names avoid reserved Windows basenames");
    save_chat("ReadHTTPServer", json::array());
    require(sanitize_chat_title("ReadHTTPServer") == "ReadHTTPServer_2", "normalized generated names preserve collision suffixes");
    delete_chat("ReadHTTPServer");

    require(sanitize_chat_title("Why Python 3.12 over 3.14?") == "Why_Python_3.12_over_3.14%3F",
            "titles preserve versions and encode Windows-invalid question marks");
    require(display_chat_title("Why_Python_3.12_over_3.14%3F") == "Why Python 3.12 over 3.14?",
            "display titles recover punctuation without changing case");
    require(display_chat_title(sanitize_chat_title("Keep under_score and 100%")) == "Keep under_score and 100%",
            "literal underscores and percent signs round-trip");
    require(display_chat_title("old-lowercase-chat") == "old lowercase chat", "legacy names retain readable separators");
    require(sanitize_chat_title("con.txt") == "Chat_con.txt", "Windows device names remain safe with dots");
    const auto title_file = sanitize_chat_title("Why Python 3.12 over 3.14?");
    save_chat(title_file, json::array({{{"role", "user"}, {"content", "version test"}}}));
    require(load_chat(title_file).size() == 1, "encoded title filenames save and reload");
    delete_chat(title_file);

    AgentDef round_trip = parse_agent_md("---\nsecurity_mode: sandbox\ncontext_limit: 42000\nauto_summarize: true\n"
                                         "skills: []\ncommands:\n  - release\nrules:\n  - project\n---\nBody\n");
    require(round_trip.security_mode == SecurityMode::Sandbox, "agent security mode is parsed");
    require(!parse_agent_md("---\nmodel: default\n---\n").model,
            "agent model default inherits config instead of becoming a literal slug");
    require(round_trip.skills && round_trip.skills->empty(), "explicit empty capability lists are preserved");
    AgentDef reparsed = parse_agent_md(serialize_agent_md(round_trip));
    require(reparsed.context_limit == 42000 && reparsed.auto_summarize == true, "agent runtime fields survive serialization");
    require(reparsed.commands && reparsed.commands->size() == 1 && reparsed.rules && reparsed.rules->size() == 1,
            "commands and rules survive serialization");

    AgentDef original_agent;
    original_agent.name = "original";
    original_agent.prompt = "Original prompt";

    Session created = sessions.get_or_create("alpha", original_agent);
    require(created.chat_name == "alpha", "created session has its chat name");
    require(created.agent && created.agent->name == "original", "created session keeps its initial agent");

    AgentDef ignored_agent;
    ignored_agent.name = "ignored";
    Session existing = sessions.get_or_create("alpha", ignored_agent);
    require(existing.agent && existing.agent->name == "original", "get_or_create preserves the existing session agent");

    auto snapshot = sessions.get("alpha");
    require(snapshot.has_value(), "get returns an existing session snapshot");
    snapshot->provider = "snapshot-only";
    require(sessions.get("alpha")->provider.empty(), "mutating a snapshot does not mutate manager state");

    require(sessions.update("alpha",
                            [](Session& session) {
                                session.provider = "openai";
                                session.meta.status = "working";
                            }),
            "update mutates an existing session");
    auto updated = sessions.get("alpha");
    require(updated && updated->provider == "openai", "updated provider is observable in a new snapshot");
    require(updated && updated->meta.status == "working", "updated metadata is observable in a new snapshot");

    AgentDef effort_agent;
    effort_agent.name = "effort-agent";
    effort_agent.reasoning_effort = "low";
    effort_agent.model = "agent-model";
    sessions.set_agent("alpha", effort_agent);
    require(sessions.get("alpha")->effective_model() == "agent-model", "agent model is inherited when the session has no override");
    sessions.set_runtime("alpha", "codex", "", "session-model", "");
    require(sessions.get("alpha")->effective_model() == "session-model", "session model overrides the selected agent");
    sessions.set_runtime("alpha", "", "", "", "");
    require(sessions.get("alpha")->effective_model() == "agent-model", "clearing the session model restores agent inheritance");
    require(sessions.get("alpha")->effective_reasoning_effort() == "low",
            "agent effort is inherited when the session has no override");
    sessions.set_runtime("alpha", "openai", "", "", "xhigh");
    require(sessions.get("alpha")->effective_reasoning_effort() == "xhigh", "session effort overrides the selected agent");
    save_session_runtime("alpha", "openai", "", "", "xhigh");
    require(load_session_runtime("alpha").value("reasoning_effort", "") == "xhigh", "xhigh effort persists in session runtime state");
    const std::string opencode_id = load_or_create_session_opencode_id("alpha");
    require(opencode_id.rfind("ses_", 0) == 0, "OpenCode session IDs use the provider session format");
    require(load_or_create_session_opencode_id("alpha") == opencode_id, "OpenCode session ID remains stable for a conversation");
    require(load_or_create_session_opencode_id("beta") != opencode_id,
            "separate conversations receive different OpenCode session IDs");
    const std::string promoted_transient = new_transient_chat_id();
    const std::string transient_id = load_or_create_session_opencode_id(promoted_transient);
    sessions.rename(promoted_transient, "promoted-opencode");
    require(load_or_create_session_opencode_id("promoted-opencode") == transient_id,
            "temporary conversations keep their OpenCode ID when promoted");
    sessions.set_runtime("alpha", "openai", "", "", "");
    require(sessions.get("alpha")->effective_reasoning_effort() == "low", "clearing the session effort restores agent inheritance");

    Session default_profile_session = sessions.get_or_create("default-profile-live");
    require(default_profile_session.default_profile && default_profile_session.agent &&
                default_profile_session.agent->source_file == "bundled:default",
            "default session starts with the built-in Default profile in the isolated home");
    // Sessions re-read agents/default.md, so the saved file is the profile.
    const auto default_file = std::filesystem::path(std::getenv("HOME")) / ".nubols" / "agents" / "default.md";
    std::filesystem::create_directories(default_file.parent_path());
    std::ofstream(default_file) << "---\nmodel: profile-model\nsecurity_mode: sandbox\n---\n";
    AgentDef default_profile = parse_agent_md("---\nmodel: profile-model\nsecurity_mode: sandbox\n---\n");
    default_profile.name = "Default";
    sessions.refresh_agent_profile("Default", default_profile, true);
    auto refreshed_default = sessions.get("default-profile-live");
    require(refreshed_default && refreshed_default->default_profile && refreshed_default->effective_model() == "profile-model" &&
                refreshed_default->security_mode == SecurityMode::Sandbox,
            "saving the default profile refreshes live inherited sessions");
    sessions.set_security_mode("default-profile-live", SecurityMode::Default);
    require(sessions.get("default-profile-live")->security_mode == SecurityMode::Default,
            "Default is a choice of its own, also with an agent in Sandbox");
    nebula::runtime::configure_security_mode("chosen-default", SecurityMode::Default);
    require(load_session_security_mode("chosen-default") == SecurityMode::Default, "a chosen Default persists");
    save_session_security_mode("chosen-default", std::nullopt);
    require(!load_session_security_mode("chosen-default"), "and can be cleared");

    save_session_security_mode("default-profile-live", SecurityMode::Full);
    sessions.set_security_mode("default-profile-live", SecurityMode::Full);
    std::ofstream(default_file) << "---\nmodel: profile-model\n---\n";
    default_profile.security_mode = SecurityMode::Default;
    sessions.refresh_agent_profile("Default", default_profile, true);
    nebula::runtime::configure_security_mode("plain-default", SecurityMode::Default);
    require(!load_session_security_mode("plain-default"), "with an agent in Default there is nothing to keep");
    require(sessions.get("default-profile-live")->security_mode == SecurityMode::Full,
            "profile refresh preserves an explicit session security mode");

    std::filesystem::create_directories(std::filesystem::path(std::getenv("HOME")) / ".nubols" / "agents");
    const auto default_profile_path = std::filesystem::path(std::getenv("HOME")) / ".nubols" / "agents" / "default.md";
    {
        std::ofstream profile(default_profile_path);
        profile << "---\nmodel: persisted-profile-model\nsecurity_mode: sandbox\n---\n";
    }
    const SessionExplanation persisted_default = explain_session("persisted-default-profile");
    // agents/default.md is the Default agent: its model and security apply.
    require(persisted_default.model.value == "persisted-profile-model" && persisted_default.security_mode == "sandbox",
            "an inactive default session follows the Default agent's model and security");
    std::filesystem::remove(default_profile_path);

    save_session_runtime("legacy-default-model", "codex", "https://example.invalid", "default", "medium");
    const Session legacy_default = sessions.get_or_create("legacy-default-model");
    require(legacy_default.provider.empty() && legacy_default.url.empty() && legacy_default.model.empty(),
            "legacy literal default model state is recovered as inheritance");

    save_session_security_mode("alpha", SecurityMode::Full);
    require(load_session_security_mode("alpha") == SecurityMode::Full, "security mode persists with the session");
    sessions.set_security_mode("alpha", SecurityMode::Sandbox);
    require(sessions.get("alpha")->security_mode == SecurityMode::Sandbox, "live session security mode can be changed independently");

    std::filesystem::create_directories("project/src");
    std::string resolved_cwd;
    std::string cwd_error;
    require(save_session_cwd("alpha", "project", resolved_cwd, cwd_error), "session CWD accepts an existing workspace directory");
    require(std::filesystem::path(resolved_cwd) == std::filesystem::canonical("project"),
            "session CWD resolves to an absolute directory");
    require(load_session_cwd("alpha") == resolved_cwd, "session CWD survives persistence");
    require(load_session_cwd_updated_at_ms("alpha") > 0, "session CWD records its update time");
    json cwd_event = passive_session_cwd_event(std::filesystem::canonical(".").string(), resolved_cwd);
    require(cwd_event.value("role", "") == "event" && cwd_event.value("passive", false) &&
                cwd_event.value("trigger", "") == "cwd_changed" && cwd_event.value("cwd", "") == resolved_cwd,
            "session CWD notification is a passive persisted event");
    json moves = json::array({{{"role", "user"}, {"content", "hi"}}});
    append_session_cwd_event(moves, "/w", "/w/a");
    append_session_cwd_event(moves, "/w/a", "/w/b");
    require(moves.size() == 2 && moves.back().value("previous_cwd", "") == "/w" && moves.back().value("cwd", "") == "/w/b",
            "consecutive directory changes share one notice from the first directory to the latest");
    append_session_cwd_event(moves, "/w/b", "/w");
    require(moves.size() == 1, "a directory change back to where it started leaves no notice");
    moves.push_back({{"role", "assistant"}, {"content", "ok"}});
    append_session_cwd_event(moves, "/w", "/w/a");
    append_session_cwd_event(moves, "/w/a", "/w/c");
    require(moves.size() == 3 && moves.back().value("previous_cwd", "") == "/w",
            "a notice after a reply merges only with later changes");
    sessions.set_cwd("alpha", resolved_cwd);
    require(sessions.get("alpha")->cwd == resolved_cwd, "live session CWD can be updated without recreating the session");

    sessions.remove("alpha");
    auto recovered = sessions.get_or_create("alpha");
    require(recovered.cwd == resolved_cwd && recovered.cwd_updated_at_ms > 0 && recovered.security_mode == SecurityMode::Full &&
                recovered.reasoning_effort == "xhigh",
            "a recreated runtime session restores persisted state");

    auto stream = sessions.event_bus("restart-stream");
    std::atomic<bool> stream_closed{false};
    std::thread stream_reader([&] {
        size_t cursor = 0;
        stream_closed.store(stream->pop(cursor, std::chrono::seconds(2)).state == EventChannel::Read::State::Closed);
    });
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
    sessions.close_event_bus("restart-stream");
    stream_reader.join();
    require(stream_closed.load(), "closing a session event bus disconnects a waiting stream");

    require(!save_session_cwd("alpha", "missing", resolved_cwd, cwd_error), "session CWD rejects missing directories");
    std::filesystem::create_directories("vanishing");
    require(save_session_cwd("alpha", "vanishing", resolved_cwd, cwd_error), "session CWD accepts a directory before it is removed");
    sessions.set_cwd("alpha", resolved_cwd);
    std::filesystem::remove_all("vanishing");
    require(load_session_cwd("alpha") == std::filesystem::canonical(".").string(),
            "a deleted session CWD safely falls back to the workspace root");
    require(explain_session("alpha").cwd == std::filesystem::canonical(".").string(),
            "live session state reports the safe CWD fallback");
    require(save_session_cwd("alpha", "/tmp", resolved_cwd, cwd_error) && resolved_cwd == "/tmp",
            "session CWD accepts an external project directory");
    require(load_session_cwd("alpha") == "/tmp", "external session CWD survives persistence");
    require(save_session_cwd("alpha", "project", resolved_cwd, cwd_error), "session CWD can return to a workspace-relative project");

    Session stable_copy = *updated;
    std::vector<std::thread> creators;
    for (int worker = 0; worker < 4; ++worker) {
        creators.emplace_back([worker, &sessions] {
            for (int i = 0; i < 250; ++i) {
                std::string name = "bulk-" + std::to_string(worker) + "-" + std::to_string(i);
                sessions.get_or_create(name);
                sessions.update(name, [](Session& session) {
                    session.model = "test-model";
                });
            }
        });
    }
    for (auto& thread : creators)
        thread.join();
    require(stable_copy.chat_name == "alpha" && stable_copy.provider == "openai", "session snapshots survive concurrent map growth");

    // The bulk chats above pushed idle "alpha" out of memory (at most
    // kMaxIdleSessions stay loaded); opening it again loads it back.
    sessions.get_or_create("alpha");
    sessions.rename("alpha", "renamed");
    require(!sessions.get("alpha"), "rename removes the old live-session key");
    auto renamed = sessions.get("renamed");
    require(renamed && renamed->chat_name == "renamed", "rename updates the session snapshot chat name");

    sessions.remove("renamed");
    require(!sessions.get("renamed"), "remove deletes the live session");
    require(!sessions.update("renamed", [](Session&) {}), "update reports a missing session");

    json messages = json::array({{{"role", "user"}, {"content", "hello"}}});
    save_chat("stored", messages);
    require(chat_exists("stored"), "save_chat creates persisted chat state");
    require(pending_input_snapshot("stored",
                                   [](PendingInputSnapshot& snapshot) {
                                       snapshot.entries.push_back("next");
                                       return true;
                                   })
                .has_value(),
            "store pending message");
    require(rename_chat("stored", "stored-renamed"), "rename_chat moves persisted chat state");
    require(!chat_exists("stored") && chat_exists("stored-renamed"), "persisted rename updates source and destination paths");
    require(load_chat("stored-renamed") == messages, "persisted rename preserves messages");
    const auto pending_after_rename = pending_input_snapshot("stored-renamed");
    require(pending_after_rename && pending_after_rename->entries == json::array({"next"}) && !chat_namespace_exists("stored"),
            "pending message follows rename");
    require(delete_chat("stored-renamed"), "delete_chat removes persisted chat state");
    require(!chat_exists("stored-renamed"), "deleted chat no longer exists");

    save_chat("delegation-parent", json::array());
    save_chat("delegation-child", json::array());
    SessionMeta child_meta;
    child_meta.kind = "subagent";
    child_meta.parent_chat = "delegation-parent";
    child_meta.status = "done";
    child_meta.terminal = true;
    child_meta.completion_id = "rename-completion";
    save_session_meta("delegation-child", child_meta);
    sessions.get_or_create("delegation-parent");
    sessions.get_or_create("delegation-child");
    notify_subagent_parent("delegation-child", child_meta);
    set_foreground_event_sink([](const std::string& chat, const json& message) {
        tui::show_background_event({{"type", "chat_event"}, {"chat", chat}, {"message", message}});
        return true;
    });
    set_active_chat("delegation-parent");
    require(offer_foreground_event("delegation-parent", {{"role", "event"}, {"content", "completion"}}),
            "completion can already be in the TUI queue");
    {
        auto queued = reserve_hook_ticket("delegation-parent");
        require(rename_chat("delegation-parent", "delegation-renamed"), "rename delegated parent on disk");
        sessions.rename("delegation-parent", "delegation-renamed");
        tui::rename_foreground_events("delegation-parent", "delegation-renamed");
        require(!tui::take_foreground_event("delegation-parent") && tui::take_foreground_event("delegation-renamed"),
                "the TUI completion queue follows the renamed parent");
        require(resolve_hook_alias(queued.chat_name) == "delegation-renamed", "queued completion follows parent rename");
        require(load_session_meta("delegation-child").parent_chat == "delegation-renamed", "persisted child follows parent rename");
        require(sessions.get("delegation-child")->meta.parent_chat == "delegation-renamed", "live child follows parent rename");
        require(take_session_notices("delegation-parent").empty(), "no completion remains under the old parent");
        require(take_session_notices("delegation-renamed").size() == 1, "pending completion follows the renamed parent once");
    }
    child_meta.completion_id = "after-rename-completion";
    notify_subagent_parent("delegation-child", child_meta); // stale parent snapshot
    require(take_session_notices("delegation-renamed").size() == 1, "completion snapshot resolves the current parent");
    {
        std::vector<std::string> announced;
        set_session_notice_settled_listener([&](const std::string& key) {
            announced.push_back(key);
        });
        post_session_notice("listener-chat",
                            {{"role", "event"}, {"event", "terminal"}, {"source", "terminal:77"}, {"content", "done"}});
        require(take_session_notices("listener-chat").size() == 1, "the running turn takes the notice");
        settle_session_notice("terminal:77");
        require(announced == std::vector<std::string>{"terminal:77"},
                "a delivered notice is announced once, so the queue drops its waiting row");
        set_session_notice_settled_listener(nullptr);
    }
    require(take_session_notices("delegation-parent").empty(), "a stale snapshot cannot notify the old parent");
    delete_chat("delegation-child");
    delete_chat("delegation-renamed");
    sessions.remove("delegation-child");
    sessions.remove("delegation-renamed");
    set_foreground_event_sink({});
    set_active_chat("");

    json with_thinking = json::array({{{"role", "user"}, {"content", "question"}},
                                      {{"role", "thinking"}, {"content", "private reasoning"}},
                                      {{"role", "assistant"}, {"content", "answer"}}});
    save_chat("thinking-policy", with_thinking);
    json durable = load_chat("thinking-policy");
    require(durable.size() == 2 && durable[0].value("role", "") == "user" && durable[1].value("role", "") == "assistant",
            "chat persistence strips transient thinking records");
    require(delete_chat("thinking-policy"), "delete thinking-policy fixture chat");

    json timestamped =
        json::array({{{"role", "user"}, {"content", "timed"}, {"created_at_ms", 1000}},
                     {{"role", "assistant"}, {"content", "reply"}, {"created_at_ms", 1100}, {"completed_at_ms", 1200}}});
    json model_projection = project_messages_for_model(timestamped);
    require(!model_projection[0].contains("created_at_ms") && !model_projection[1].contains("created_at_ms") &&
                !model_projection[1].contains("completed_at_ms"),
            "web message timestamps never enter model-visible context");
    json with_command = timestamped;
    with_command.push_back({{"role", "user"}, {"content", "/context"}, {"command_input", true}});
    with_command.push_back({{"role", "command"}, {"content", "Context snapshot"}});
    json projected_command = project_messages_for_model(with_command);
    require(projected_command.size() == with_command.size() && projected_command[2].value("role", "") == "internal" &&
                projected_command[3].value("role", "") == "internal" && projected_command[2].value("content", "missing").empty(),
            "command output stays model-invisible without shifting compaction indexes");
    json with_marker = timestamped;
    with_marker.push_back({{"role", "event"}, {"event", "compaction"}, {"content", "Context compacted"}});
    json projected_marker = project_messages_for_model(with_marker);
    require(projected_marker.size() == with_marker.size() && projected_marker.back().value("role", "") == "internal" &&
                projected_marker.back().value("content", "missing").empty(),
            "the compaction marker is UI-only and never reaches the model as an event");
    json steered = json::array({{{"role", "user"}, {"content", "also add tests"}, {"harness", "Steering note."}, {"steered", true}}});
    json projected_steer = project_messages_for_model(steered);
    require(projected_steer[0].value("content", "") == "<system-reminder>\nSteering note.\n</system-reminder>\n\nalso add tests" &&
                !projected_steer[0].contains("harness") && !projected_steer[0].contains("steered"),
            "a harness note reaches the model as a system reminder beside the user's words");
    require(steered[0].value("content", "") == "also add tests", "the stored message keeps only what the user wrote");
    const json change_record = {{"id", "chg_1"}, {"path", "a.txt"}, {"patch", "diff --git a/a.txt b/a.txt"}, {"after_blob", "abc"}};
    json edits = json::array(
        {{{"role", "tool_result"},
          {"name", "edit_file"},
          {"result", {{"ok", true}, {"path", "a.txt"}, {"action", "updated"}, {"replacements", 1}, {"change", change_record}}}},
         {{"role", "tool_result"}, {"name", "workspace_changes"}, {"result", {{"ok", true}, {"change", change_record}}}}});
    json projected_edits = project_messages_for_model(edits);
    const json& compact_edit = projected_edits[0]["result"];
    require(!compact_edit.contains("change") && compact_edit.value("change_id", "") == "chg_1" &&
                compact_edit.value("action", "") == "updated" && compact_edit.value("replacements", 0) == 1,
            "edit results reach the model with only the change id");
    require(projected_edits[1]["result"]["change"] == change_record, "workspace_changes keeps the record the model asked for");
    require(edits[0]["result"]["change"] == change_record, "the stored edit result keeps the full record for the UI diff");

    {
        auto& manager = SessionManager::instance();
        const auto count = manager.list().size();
        AgentDef plain;
        for (int i = 0; i < 100; ++i) {
            const auto abandoned = new_transient_chat_id();
            manager.get_or_create(abandoned, plain);
            const auto id = load_or_create_session_opencode_id(abandoned);
            require(manager.release_unused_transient(abandoned), "unused transient can be retired");
            require(!manager.get(abandoned) && load_or_create_session_opencode_id(abandoned) != id,
                    "transient session and provider identity are released");
            discard_transient_session_state(abandoned);
        }
        require(manager.list().size() == count, "empty transient churn does not grow session registry");
        const auto protected_chat = new_transient_chat_id();
        manager.get_or_create(protected_chat, plain);
        const auto run = RunRegistry::instance().start(protected_chat, "test", "test");
        require(!manager.release_unused_transient(protected_chat), "active transient run is preserved");
        RunRegistry::instance().finish(run, "success");
        AgentDef hooked;
        hooked.hooks = std::vector<std::string>{"scheduled"};
        manager.set_agent(protected_chat, hooked);
        require(!manager.release_unused_transient(protected_chat), "hook owner is preserved");
        manager.set_agent(protected_chat, plain);
        record_session_usage(protected_chat, {{"total_tokens", 1}}, "chat", true, 1);
        require(!manager.release_unused_transient(protected_chat), "transient with prior work is preserved");
        manager.remove(protected_chat);
        discard_transient_session_state(protected_chat);
    }

    const std::string transient = new_transient_chat_id();
    std::vector<std::thread> usage_writers;
    for (int worker = 0; worker < 4; ++worker) {
        usage_writers.emplace_back([&transient] {
            for (int i = 0; i < 100; ++i) {
                record_llm_request(transient, "test", "success", {{"prompt_tokens", 1}, {"completion_tokens", 1}, {"total_tokens", 2}},
                                   true, static_cast<size_t>(i));
            }
        });
    }
    for (auto& thread : usage_writers)
        thread.join();
    json transient_usage = load_session_usage(transient);
    require(transient_usage["cumulative_usage"].value("requests", 0) == 400, "transient usage updates are synchronized");
    const json transient_log = session_request_log(transient);
    require(!transient_usage.contains("llm_request_log") && transient_log.size() == 400, "request ledger records every model request");
    std::set<std::string> usage_event_ids;
    for (const auto& entry : transient_log)
        usage_event_ids.insert(entry.value("event_id", ""));
    require(usage_event_ids.size() == 400 && usage_event_ids.count("") == 0, "request ledger event ids are stable and unique");

    json compact = {{"start_index", 0}, {"end_index", 1}, {"summary", "summary"}};
    save_session_compaction(transient, compact);
    SessionMeta transient_meta;
    transient_meta.status = "working";
    save_session_meta(transient, transient_meta);
    transfer_session_usage(transient, "promoted");
    transfer_session_compaction(transient, "promoted");
    transfer_session_meta(transient, "promoted");
    require(load_session_usage("promoted")["cumulative_usage"].value("requests", 0) == 400,
            "transient usage transfers to persisted session state");
    require(session_request_log("promoted").size() == 400 && session_request_log(transient).empty(),
            "the daily records follow the chat's new name");
    require(load_session_compaction("promoted").value("summary", "") == "summary",
            "transient compaction transfers to persisted session state");
    require(load_session_meta("promoted").status == "working", "transient metadata transfers to persisted session state");

    std::vector<std::thread> active_writers;
    for (int worker = 0; worker < 4; ++worker) {
        active_writers.emplace_back([worker] {
            for (int i = 0; i < 25; ++i)
                set_active_chat("active-" + std::to_string(worker) + "-" + std::to_string(i));
        });
    }
    for (auto& thread : active_writers)
        thread.join();
    set_active_chat("active-final");
    require(active_chat() == "active-final", "active-chat state is synchronized");
    clear_active_chat();
    require(active_chat().empty(), "active-chat state can be cleared safely");

    json repeated_reads = json::array(
        {{{"role", "tool_use"}, {"name", "read_file"}, {"id", "read-1"}, {"args", {{"path", "./src/file.cc"}, {"line_start", 1}}}},
         {{"role", "tool_result"},
          {"name", "read_file"},
          {"id", "read-1"},
          {"result", {{"ok", true}, {"path", "./src/file.cc"}, {"line_start", 1}, {"line_end", 2}, {"content", "one\ntwo\n"}}}},
         {{"role", "tool_use"}, {"name", "read_file"}, {"id", "read-2"}, {"args", {{"path", "src/file.cc"}, {"line_start", 1}}}},
         {{"role", "tool_result"},
          {"name", "read_file"},
          {"id", "read-2"},
          {"result", {{"ok", true}, {"path", "src/file.cc"}, {"line_start", 1}, {"line_end", 2}, {"content", "one\ntwo\n"}}}}});
    json projected_reads = project_messages_for_model(repeated_reads);
    require(projected_reads[3]["result"].value("deduplicated", false),
            "identical repeated ReadFile content is omitted from model context");
    require(projected_reads[3]["result"].value("same_as", "") == "read-1", "the repeat points at the earlier tool call");
    require(projected_reads[1]["result"].value("content", "") == "one\ntwo\n" &&
                !projected_reads[1]["result"].contains("deduplicated"),
            "the earlier, already-sent ReadFile result is never rewritten");
    // A third identical read also points at the first, full one.
    json thrice = repeated_reads;
    thrice.push_back(
        {{"role", "tool_use"}, {"name", "read_file"}, {"id", "read-3"}, {"args", {{"path", "src/file.cc"}, {"line_start", 1}}}});
    thrice.push_back(
        {{"role", "tool_result"},
         {"name", "read_file"},
         {"id", "read-3"},
         {"result", {{"ok", true}, {"path", "src/file.cc"}, {"line_start", 1}, {"line_end", 2}, {"content", "one\ntwo\n"}}}});
    json thrice_projection = project_messages_for_model(thrice);
    require(thrice_projection[5]["result"].value("same_as", "") == "read-1", "every repeat points at the first full read");
    // Appending a repeat leaves every earlier projected message unchanged.
    json first_two = project_messages_for_model(json::array({repeated_reads[0], repeated_reads[1]}));
    require(json::array({thrice_projection[0], thrice_projection[1]}) == first_two,
            "a later repeat never changes the messages already sent");
    require(repeated_reads[1]["result"].value("content", "") == "one\ntwo\n", "model projection never mutates raw persisted history");

    json distinct_reads = repeated_reads;
    distinct_reads[3]["result"]["line_start"] = 3;
    distinct_reads[3]["result"]["line_end"] = 4;
    json distinct_projection = project_messages_for_model(distinct_reads);
    require(!distinct_projection[3]["result"].value("deduplicated", false), "different ReadFile ranges are retained");

    json changed_reads = repeated_reads;
    changed_reads[3]["result"]["content"] = "changed\ncontent\n";
    json changed_projection = project_messages_for_model(changed_reads);
    require(!changed_projection[3]["result"].value("deduplicated", false) &&
                changed_projection[1]["result"].value("content", "") == "one\ntwo\n",
            "changed file contents retain both reads");

    json passive_event = {{"role", "event"},
                          {"hook", "workspace"},
                          {"source", "frontend"},
                          {"passive", true},
                          {"content", "The user reverted src/file.cc."}};
    std::string passive_text = remote::event_content_for_model(passive_event);
    require(passive_text.find("did not trigger an agent turn") != std::string::npos,
            "passive workspace events explicitly state that no turn was triggered");

    std::cout << "PASS: session manager snapshots and lifecycle\n";
    return 0;
}
