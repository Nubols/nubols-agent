#include "runtime/configuration/commands.hpp"
#include "agent/context.hpp"
#include "config/agent_md.hpp"
#include "config/config.hpp"
#include "config/ext_commands.hpp"
#include "remote/claude_cli_source.hpp"
#include "remote/model_catalog.hpp"
#include "remote/plan_limit_sources.hpp"
#include "runtime/configuration/capabilities.hpp"
#include "runtime/configuration/configuration.hpp"
#include "runtime/configuration/tool_catalog.hpp"
#include "runtime/execution/command_executor.hpp"
#include "runtime/usage/plan_limits.hpp"
#include "runtime/usage/usage.hpp"
#include "security/security_mode.hpp"
#include "session/session.hpp"
#include "session/session_explain.hpp"
#include "session/session_manager.hpp"
#include "tools/bash.hpp"
#include "tools/registry.hpp"
#include <algorithm>
#include <map>
#include <sstream>

using json = nlohmann::json;
namespace {
bool frontmatter_trimmed_empty(const std::string& text) {
    return text.find_first_not_of(" \t\r\n") == std::string::npos;
}
} // namespace
namespace nebula::runtime {
static const std::vector<std::pair<std::string, std::string>>& builtins() {
    static const std::vector<std::pair<std::string, std::string>> entries = {
        {"config", "Configure global defaults"},
        {"context", "Show context window usage and settings"},
        {"usage", "Show daily usage: /usage [1d..3650d] [costs]"},
        {"compact", "Summarize part of the chat into session memory: /compact [guidance]"},
        {"effort", "Set reasoning effort: /effort <effort-level> (no args = list available)"},
        {"security", "Set security mode: /security default|sandbox|full"},
        {"cwd", "Show session files or set the project directory: /cwd [path]"},
        {"commands", "List user commands"},
        {"rules", "Inspect active rules and their sources"},
        {"agent", "Set the session agent: /agent <name|default> (no args shows current agent)"},
        {"safe", "Add a pattern to the safe list: /safe <pattern>"},
        {"unsafe", "Add a pattern to the unsafe list: /unsafe <pattern>"},
        {"agents", "List available agents"},
        {"help", "Show available commands"},
        {"fork", "Fork through the latest assistant reply (TUI), or use a message Fork action"},
    };
    return entries;
}
json command_catalog(const std::string& cwd) {
    auto entries = builtins();
    for (const auto& command : all_ext_commands(cwd)) {
        const auto& name = command.first;
        auto it = std::find_if(entries.begin(), entries.end(), [&](const auto& entry) {
            return entry.first == name;
        });
        const auto description = command.second.description.empty() ? "User command: " + name : command.second.description;
        if (it != entries.end())
            it->second = description;
        else
            entries.push_back({name, description});
    }
    // Preserve the previous help order, then alphabetic aliases/user commands.
    static const std::vector<std::string> order = {
        "auth",   "chats", "new",      "context", "usage",    "compact", "models", "effort", "security", "config", "cwd",
        "skills", "mcps",  "commands", "agent",   "subagent", "report",  "rename", "delete", "safe",     "unsafe", "exit"};
    std::sort(entries.begin(), entries.end(), [&](const auto& a, const auto& b) {
        auto ai = std::find(order.begin(), order.end(), a.first), bi = std::find(order.begin(), order.end(), b.first);
        return ai != bi ? ai < bi : a.first < b.first;
    });
    json result = json::array();
    for (const auto& entry : entries)
        result.push_back({{"name", entry.first}, {"description", entry.second}});
    return result;
}
bool is_command_line(const std::string& line) {
    if (line.empty() || line.front() != '/' || line.find('\n') != std::string::npos)
        return false;
    std::istringstream input(line.substr(1));
    std::string name;
    input >> name;
    if (all_ext_commands().count(name))
        return true;
    for (const auto& entry : builtins())
        if (entry.first == name)
            return true;
    return false;
}
std::string expand_command_template(const std::string& prompt, const std::string& args,
                                    const std::function<bool(const std::string&, std::string&, std::string&)>& run_shell,
                                    std::string& error) {
    // Quote-grouped words; quotes are removed.
    std::vector<std::string> words;
    std::string current;
    char quote = 0;
    bool started = false;
    for (char ch : args) {
        if (quote) {
            if (ch == quote)
                quote = 0;
            else
                current += ch;
        } else if (ch == '"' || ch == '\'') {
            quote = ch;
            started = true;
        } else if (std::isspace(static_cast<unsigned char>(ch))) {
            if (started)
                words.push_back(current);
            current.clear();
            started = false;
        } else {
            current += ch;
            started = true;
        }
    }
    if (started)
        words.push_back(current);
    int highest = 0;
    bool has_arguments = prompt.find("$ARGUMENTS") != std::string::npos;
    for (size_t i = 0; i + 1 < prompt.size(); ++i)
        if (prompt[i] == '$' && std::isdigit(static_cast<unsigned char>(prompt[i + 1]))) {
            size_t end = i + 1;
            while (end < prompt.size() && std::isdigit(static_cast<unsigned char>(prompt[end])))
                ++end;
            highest = std::max(highest, std::stoi(prompt.substr(i + 1, end - i - 1)));
        }
    std::string expanded;
    for (size_t i = 0; i < prompt.size();) {
        if (prompt.compare(i, 10, "$ARGUMENTS") == 0) {
            expanded += args;
            i += 10;
        } else if (prompt[i] == '$' && i + 1 < prompt.size() && std::isdigit(static_cast<unsigned char>(prompt[i + 1]))) {
            size_t end = i + 1;
            while (end < prompt.size() && std::isdigit(static_cast<unsigned char>(prompt[end])))
                ++end;
            const int index = std::stoi(prompt.substr(i + 1, end - i - 1));
            if (index >= 1 && static_cast<size_t>(index) <= words.size()) {
                if (index == highest)
                    for (size_t w = index - 1; w < words.size(); ++w)
                        expanded += (w == static_cast<size_t>(index - 1) ? "" : " ") + words[w];
                else
                    expanded += words[index - 1];
            }
            i = end;
        } else
            expanded += prompt[i++];
    }
    if (!has_arguments && highest == 0 && !frontmatter_trimmed_empty(args))
        expanded += "\n\n" + args;
    // Shell blocks: !`command`.
    std::string output;
    for (size_t i = 0; i < expanded.size();) {
        if (expanded.compare(i, 2, "!`") == 0) {
            const auto close = expanded.find('`', i + 2);
            if (close != std::string::npos) {
                std::string result;
                if (!run_shell(expanded.substr(i + 2, close - i - 2), result, error))
                    return "";
                output += result;
                i = close + 1;
                continue;
            }
        }
        output += expanded[i++];
    }
    return output;
}

static std::optional<CommandOutcome> dispatch(const std::string& chat, const std::string& line, json& messages,
                                              std::atomic<bool>* stop_flag, std::function<bool()> cancel_poll, bool inspect) {
    CommandOutcome result;
    auto text = [&](const std::string& value) {
        result.output.push_back({"text", value, {}});
    };
    auto field = [&](const std::string& name, std::vector<std::string> values) {
        result.output.push_back({"field", name, std::move(values)});
    };
    std::istringstream input(line.substr(1));
    std::string name, args;
    input >> name;
    std::getline(input >> std::ws, args);
    const auto session = SessionManager::instance().get(chat);
    const auto external = all_ext_commands(session ? session->cwd : "");
    if (inspect) {
        const bool snapshot =
            name == "usage" || (args.empty() && (name == "context" || name == "help" || name == "config" || name == "cwd" ||
                                                 name == "commands" || name == "rules" || name == "agent" || name == "agents"));
        if (!snapshot || external.count(name))
            return std::nullopt;
    }
    if (auto it = external.find(name); it != external.end()) {
        const ExtCommand& command = it->second;
        const std::string cwd = session ? session->cwd : capability_cwd();
        auto run_shell = [&](const std::string& script, std::string& output, std::string& failure) {
            CommandOptions options;
            options.cwd = cwd;
            options.stop_flag = stop_flag;
            options.cancel_poll = cancel_poll;
            if (session && session->security_mode == SecurityMode::Sandbox)
                options.sandbox_root = session->workspace_root.empty() ? cwd : session->workspace_root;
            std::string quoted = "'";
            for (char ch : script)
                quoted += ch == '\'' ? std::string("'\\''") : std::string(1, ch);
            quoted += "'";
            const auto execution = execute_command_script("/bin/bash", "-c " + quoted, "", options);
            if (!execution.error.empty() || execution.cancelled || execution.timed_out || execution.truncated) {
                failure = "!`" + script + "`: " +
                          (!execution.error.empty() ? execution.error
                           : execution.cancelled    ? std::string("cancelled")
                           : execution.timed_out    ? std::string("timed out")
                                                    : std::string("output exceeded the limit"));
                return false;
            }
            // Like OpenCode, the block becomes the command's combined output.
            output = execution.output + execution.stderr_output;
            while (!output.empty() && (output.back() == '\n' || output.back() == '\r'))
                output.pop_back();
            return true;
        };
        std::string failure;
        std::string prompt = expand_command_template(command.prompt, args, run_shell, failure);
        if (!failure.empty()) {
            text(failure + "\n");
            return result;
        }
        while (!prompt.empty() && std::isspace(static_cast<unsigned char>(prompt.back())))
            prompt.pop_back();
        while (!prompt.empty() && std::isspace(static_cast<unsigned char>(prompt.front())))
            prompt.erase(prompt.begin());
        if (prompt.empty()) {
            text("/" + name + " expanded to an empty prompt.\n");
            return result;
        }
        result.data["command"] = {{"name", name}, {"path", command.path}};
        if (command.subagent.value_or(false)) {
            const auto tool = ToolRegistry::instance().find("create_subagent");
            if (!tool) {
                text("Subagents are not available here.\n");
                return result;
            }
            ToolContext context;
            context.session_name = chat;
            json request = {{"name", name}, {"task", prompt}};
            if (!command.agent.empty())
                request["agent"] = command.agent;
            json created = tool->fn(request, context);
            if (created.contains("error")) {
                text(created["error"].get<std::string>() + "\n");
                return result;
            }
            if (!command.model.empty()) {
                if (const auto route = find_runtime_model(command.model))
                    configure_model_selection(created["chat"], route->provider, route->url,
                                              route->slug.substr(route->provider.size() + 1));
            }
            field("Subagent", {created.value("chat", "")});
            result.data["subagent"] = created;
            return result;
        }
        if (!command.agent.empty()) {
            const auto applied = configure_session(chat, {{"agent", command.agent}});
            if (applied.contains("error")) {
                text(applied["error"].get<std::string>() + "\n");
                return result;
            }
            field("Agent", {command.agent});
        }
        if (!command.model.empty()) {
            const auto route = find_runtime_model(command.model);
            if (!route) {
                text("/" + name + ": unknown model " + command.model + " (use provider/model, as in /models)\n");
                return result;
            }
            configure_model_selection(chat, route->provider, route->url, route->slug.substr(route->provider.size() + 1));
            field("Model", {command.model});
        }
        result.user_message = std::move(prompt);
        result.run_agent = true;
        return result;
    }
    if (name == "help" || name == "commands") {
        result.output.push_back({"heading", name == "help" ? "Commands:" : "User commands:", {}});
        auto catalog = command_catalog(session ? session->cwd : "");
        if (name == "commands")
            std::sort(catalog.begin(), catalog.end(), [](const auto& a, const auto& b) {
                return a["name"].template get<std::string>() < b["name"].template get<std::string>();
            });
        for (const auto& item : catalog) {
            const std::string n = item["name"];
            const bool user = external.count(n) != 0;
            // Previous /help excludes aliases and user-defined commands.
            if (name == "help" && (user || n == "help" || n == "agents"))
                continue;
            if (name == "commands" && !user)
                continue;
            result.output.push_back({"list", n, {item["description"]}});
        }
        if (name == "commands" && external.empty())
            text("  No user commands found.\n");
        if (name == "help")
            result.data = {{"commands", catalog}};
        return result;
    }
    if (name == "rules") {
        const auto current = SessionManager::instance().get_or_create(chat);
        const auto rules = effective_rules(current);
        result.data["rules"] = json::array();
        result.output.push_back({"heading", "Active rules", {}});
        size_t order = 0;
        for (const auto& rule : rules) {
            result.data["rules"].push_back({{"order", ++order},
                                            {"name", rule.source.name},
                                            {"kind", rule.source.kind},
                                            {"source", rule.source.path},
                                            {"scope", rule.source.scope},
                                            {"overridden", rule.source.overridden},
                                            {"content", rule.content}});
            text(std::to_string(order) + ". " + rule.source.name + "\n");
            field("Source", {rule.source.path});
            field("Scope", {rule.source.scope});
            for (const auto& path : rule.source.overridden)
                field("Overrides", {path});
        }
        if (rules.empty())
            text("  No active rules.\n");
        return result;
    }
    if (name == "safe" || name == "unsafe") {
        if (args.empty()) {
            text("Usage: /" + name + " <pattern>\n");
            return result;
        }
        if (name == "safe")
            add_safe_pattern(args);
        else
            add_unsafe_pattern(args);
        text("Added to " + name + " list: " + args + "\n");
        return result;
    }
    if (name == "config") {
        std::optional<bool> compact, hooks;
        json numeric = json::object();
        std::istringstream settings(args);
        std::string setting, value;
        while (settings >> setting) {
            bool valid = bool(settings >> value);
            if (valid && (setting == "auto-compact" || setting == "hooks" || setting == "token-budget" ||
                          setting == "scroll-chat-on-turn-end" || setting == "conversation-screen" || setting == "hide-thinking" ||
                          setting == "subagents" || setting == "send-message")) {
                valid = value == "on" || value == "off";
                if (valid && setting == "auto-compact")
                    compact = value == "on";
                else if (valid && setting == "hooks")
                    hooks = value == "on";
                else if (valid)
                    numeric[setting == "token-budget"          ? "token_budget_enabled"
                            : setting == "hide-thinking"       ? "hide_thinking"
                            : setting == "subagents"           ? "subagents"
                            : setting == "send-message"        ? "send_message"
                            : setting == "conversation-screen" ? "conversation_screen"
                                                               : "scroll_chat_on_turn_end"] = value == "on";
            } else if (valid && setting == "security") {
                numeric["security_mode"] = value;
            } else if (valid && (setting == "budget-tokens" || setting == "compact-tokens")) {
                try {
                    size_t end = 0;
                    const auto amount = std::stoll(value, &end);
                    valid = end == value.size();
                    if (valid)
                        numeric[setting == "budget-tokens" ? "token_budget_tokens" : "auto_compact_tokens"] = amount;
                } catch (...) {
                    valid = false;
                }
            } else
                valid = false;
            if (!valid) {
                text("Usage: /config [auto-compact on|off] [hooks on|off] [token-budget on|off] [scroll-chat-on-turn-end on|off] "
                     "[conversation-screen on|off] [hide-thinking on|off] [subagents on|off] [send-message on|off] [security "
                     "default|sandbox|full] "
                     "[budget-tokens "
                     "50000..5000000] [compact-tokens >=100000]\n");
                return result;
            }
        }
        if (compact)
            numeric["auto_compact"] = *compact;
        if (hooks)
            numeric["hooks"] = *hooks;
        if (!numeric.empty()) {
            const auto applied = configure_defaults(numeric);
            if (applied.contains("error")) {
                text(applied["error"].get<std::string>() + "\n");
                return result;
            }
        }
        result.data = configuration_defaults();
        return result;
    }
    if (name == "usage") {
        int days = 7;
        bool costs = false, period = false;
        std::istringstream options(args);
        std::string option;
        while (options >> option) {
            if (option == "costs" && !costs) {
                costs = true;
                continue;
            }
            if (!period && option.size() > 1 && option.back() == 'd' &&
                std::all_of(option.begin(), option.end() - 1, [](unsigned char ch) {
                    return ch >= '0' && ch <= '9';
                })) {
                try {
                    days = std::stoi(option.substr(0, option.size() - 1));
                } catch (...) {
                    days = 0;
                }
                period = true;
                if (days >= 1 && days <= 3650)
                    continue;
            }
            text("Usage: /usage [1d..3650d] [costs]\n");
            return result;
        }
        refresh_plan_limits(std::chrono::seconds(4));
        result.data = usage_snapshot(days);
        result.data["costs"] = costs;
        result.data["claudeUsageWindows"] = claude_cli_usage_windows();
        result.data["planWindows"] = nebula::runtime::plan_windows();
        result.output.push_back({"usage", "", {}});
        return result;
    }
    if (chat.empty()) {
        text("No active session.\n");
        return result;
    }
    if (name == "context") {
        const auto fresh = load_chat(chat);
        if (fresh.size() > messages.size())
            messages = fresh;
        result.data = context_snapshot(chat, messages);
        result.output.push_back({"context", "", {}});
    } else if (name == "compact") {
        text(compact_session_context(chat, args, messages) ? "Context compacted; full history retained.\n"
                                                           : "Nothing compacted; recent work or the previous summary was retained.\n");
    } else if (name == "cwd") {
        if (args.empty()) {
            field("Directory", {load_session_cwd(chat)});
            if (is_transient_chat(chat))
                field("Files", {nebula_dir() + "/chats/", "saved after the first message"});
            else {
                field("Session", {nebula_dir() + "/chats/" + chat + ".json"});
                field("Settings", {nebula_dir() + "/chats/" + chat + ".session"});
            }
        } else {
            const auto change = configure_session_cwd(chat, args);
            if (!change.error.empty()) {
                text("Cannot change session directory: " + change.error + "\n");
                return result;
            }
            if (!messages.empty() && change.previous != change.resolved) {
                append_session_cwd_event(messages, change.previous, change.resolved);
                result.history_changed = true;
            }
            field("Directory", {change.resolved});
        }
    } else if (name == "security" && args.empty()) {
        // Without a mode: the current one and the choices, as the TUI picker shows them.
        const std::string current = explain_session(chat).security_mode;
        field("Security", {current});
        result.data = {
            {"current", current},
            {"usage", "/security default|sandbox|full"},
            {"choices",
             json::array(
                 {{{"value", "default"}, {"label", "Default"}, {"description", "Agent permissions, unrestricted filesystem"}},
                  {{"value", "sandbox"}, {"label", "Sandbox"}, {"description", "Agent permissions, writes limited to the workspace"}},
                  {{"value", "full"}, {"label", "Full access"}, {"description", "No approvals, unrestricted filesystem"}}})}};
    } else if (name == "security") {
        const auto applied = configure_session(chat, {{"security_mode", args}});
        if (applied.contains("error"))
            text("Unknown security mode: " + args + "\nUsage: /security default|sandbox|full\n");
        else
            field("Security", {security_mode_name(*parse_security_mode(args))});
    } else if (name == "effort" && args.empty()) {
        const auto explanation = explain_session(chat);
        const std::string current = explanation.reasoning_effort.value;
        field("Effort", {current.empty() ? "(none)" : current});
        result.data = {
            {"current", current},
            {"usage", "/effort low|medium|high|xhigh|max|default"},
            {"choices",
             json::array({
                 {{"value", "low"},
                  {"label", "Low"},
                  {"description", "Fastest replies with minimal thinking, for quick edits and simple questions"}},
                 {{"value", "medium"}, {"label", "Medium"}, {"description", "Balanced speed and reasoning for most tasks"}},
                 {{"value", "high"}, {"label", "High"}, {"description", "Deeper reasoning for complex refactors and debugging"}},
                 {{"value", "xhigh"}, {"label", "XHigh"}, {"description", "Extended reasoning for hard, multi-file problems"}},
                 {{"value", "max"},
                  {"label", "Max"},
                  {"description", "The largest reasoning budget, for the toughest investigations"}},
             })}};
    } else if (name == "effort") {
        const auto applied = configure_session(chat, {{"reasoning_effort", args}});
        if (applied.contains("error"))
            text("Unknown effort: " + args + "\nUsage: /effort none|minimal|low|medium|high|xhigh|max|default\n");
        else if (args != "default")
            field("Effort", {args});
    } else if (name == "agent" || name == "agents") {
        if (name == "agents" && !args.empty()) {
            text("Usage: /agents (no args shows list)\n");
            return result;
        }
        if (args.empty()) {
            auto explanation = explain_session(chat);
            field("Agent", {explanation.has_agent ? explanation.agent : "Default"});
            if (name == "agent")
                return result;
            field("Model", {explanation.model.value.empty() ? "(none)" : explanation.model.value,
                            explanation.provider.value.empty() ? "(none)" : explanation.provider.value});
            field("Effort", {explanation.reasoning_effort.value.empty() ? "(none)" : explanation.reasoning_effort.value});
            field("Tools", {std::to_string(explanation.tools_count)});
            text("\n");
            auto agents = list_agents(session ? session->cwd : "");
            result.output.push_back({"heading", "Available agents", {}});
            text("  Default (/agent default)\n");
            for (const auto& agent : agents)
                if (agent != "default")
                    text("  " + agent + "\n");
        } else {
            const auto applied = configure_session(chat, {{"agent", args == "Default" ? "default" : args}});
            if (applied.contains("error"))
                text(applied["error"].get<std::string>() + "\n");
            else {
                const auto agent = applied["settings"]["agent"].get<std::string>();
                field("Agent", {agent == "default" ? "Default" : agent});
            }
        }
    } else if (name == "fork")
        text("Use Fork under a reply to continue from it in a new chat.\n");
    else
        text("Unknown command: /" + name + "  (try /help)\n");
    return result;
}

std::optional<CommandOutcome> inspect_session_command(const std::string& chat, const std::string& line) {
    if (line.empty() || line.front() != '/' || line.find_first_of("\r\n") != std::string::npos)
        return std::nullopt;
    json messages = json::array();
    return dispatch(chat, line, messages, nullptr, {}, true);
}

CommandOutcome dispatch_session_command(const std::string& chat, const std::string& line, json& messages, std::atomic<bool>* stop_flag,
                                        std::function<bool()> cancel_poll) {
    return dispatch(chat, line, messages, stop_flag, std::move(cancel_poll), false).value();
}
} // namespace nebula::runtime
