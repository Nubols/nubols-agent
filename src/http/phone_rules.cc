#include "http/phone_rules.hpp"

#include <algorithm>
#include <regex>
#include <set>

namespace nebula::http {
namespace {
using json = nebula::Json;

constexpr const char* kOnComputer = "Only on the computer itself.";
constexpr const char* kLevel = "This device may not do that. Change it on your computer, in Settings, Remote controls.";
constexpr const char* kSettings =
    "This device may not change settings. Give it full access on your computer, in Settings, Remote controls.";
constexpr const char* kTerminal = "This device may not use the terminal. Allow it on your computer, in Settings, Remote controls.";
constexpr const char* kHidden = "This phone cannot see that session.";

struct Rule {
    PhoneLevel level;
    const char* method;
    std::regex path;
    // Also shows or starts other sessions: not for a phone with chosen ones.
    bool every_chat = false;
};

const std::vector<Rule>& rules() {
    using L = PhoneLevel;
    // ECMAScript, matched whole. "C" is one session.
    static const std::vector<Rule> all = [] {
        std::vector<Rule> out;
        const auto add = [&](L level, const char* method, const std::string& path, bool every_chat = false) {
            out.push_back({level, method, std::regex(path, std::regex::optimize), every_chat});
        };
        const std::string chat = "/chat/[^/]+";
        add(L::View, "GET", "/version|/runtime/capabilities|/sessions|/chats|/chats/search|/runs|/runs/events|/sidebar/order");
        // What the interface needs to show models and agents; none of it holds a key.
        add(L::View, "GET", "/models|/commands|/agents|/capabilities|/configuration/defaults|/providers|/auth/[a-z]+|/usage/limits");
        add(L::View, "GET", "/usage|/changes/[^/]+", true);
        add(L::View, "GET", "/changes");
        add(L::View, "GET", chat + "(/(events|stream|pending|queue|session|system-prompt|agent|terminals))?");
        add(L::View, "PUT", chat + "/read");
        add(L::View, "DELETE", "/phone-access/self");
        add(L::View, "GET", "/phone-access/self");

        add(L::Ask, "POST", chat + "(/(queue|pending|cancel|commands/inspect|title/apply|resume|images))?");
        add(L::Ask, "DELETE", chat + "/(queue/[^/]+|transient)");
        add(L::Ask, "PUT", chat + "/(title|pin|model|effort|agent|cwd)");
        add(L::Ask, "POST", "/chats/transient|/runs/[^/]+/cancel", true);
        add(L::Ask, "POST", "/files/(upload|pasted-image)");
        add(L::Ask, "DELETE", "/files/(attachment|pasted-image)");

        add(L::Full, "POST", chat + "/(input|queue/[^/]+/steer|subagents|report)");
        add(L::Full, "PUT", chat + "/(security-mode|capabilities)");
        add(L::Full, "DELETE", chat);
        add(L::Full, "POST", chat + "/fork|/changes/[^/]+/(revert|unrevert)", true);
        add(L::Full, "PUT", "/sidebar/order", true);
        add(L::Full, "GET", "/workspace/(files|file|raw)");
        add(L::Full, "PUT", "/workspace/file");
        add(L::Full, "POST", "/workspace/rename");
        return out;
    }();
    return all;
}
} // namespace

std::string phone_level_name(PhoneLevel level) {
    return level == PhoneLevel::View ? "view" : level == PhoneLevel::Full ? "full" : "ask";
}

std::optional<PhoneLevel> parse_phone_level(const std::string& name) {
    for (const auto level : {PhoneLevel::View, PhoneLevel::Ask, PhoneLevel::Full})
        if (name == phone_level_name(level))
            return level;
    return std::nullopt;
}

bool PhoneGrant::may_see(const std::string& chat) const {
    return !chats || std::find(chats->begin(), chats->end(), chat) != chats->end();
}

// Agents, capabilities, providers and defaults. Not who may control the
// computer: that stays on it, so a lost phone lets nobody else in.
static bool phone_path_configures(const std::string& method, const std::string& path) {
    static const std::regex changes("/agents/[^/]+|/capabilities/[a-z]+/[^/]+|/configuration/(defaults|documents/[a-z]+/[^/]+)|"
                                    "/mcps(/[^/]+/auth|/auth/callback)?|/providers(/[a-z0-9-]+)?|/auth/[a-z]+|/auth/chatgpt/[^/]+(/callback)?",
                                    std::regex::optimize);
    static const std::regex reads("/configuration/(documents|entries)/[a-z]+/[^/]+|/mcps|/auth/chatgpt/[^/]+", std::regex::optimize);
    return std::regex_match(path, method == "GET" ? reads : changes);
}

std::string phone_path_chat(const std::string& path) {
    static const std::string prefix = "/chat/";
    if (path.rfind(prefix, 0) != 0)
        return "";
    return path.substr(prefix.size(), path.find('/', prefix.size()) - prefix.size());
}

bool phone_path_terminal(const std::string& method, const std::string& path) {
    static const std::regex opens("/chat/[^/]+/terminals(/[^/]+/(input|size|stop))?", std::regex::optimize);
    static const std::regex shows("/chat/[^/]+/terminals/[^/]+/stream", std::regex::optimize);
    return (method == "POST" && std::regex_match(path, opens)) || (method == "GET" && std::regex_match(path, shows));
}

bool phone_path_writes(const std::string& method, const std::string& path) {
    const std::string chat = phone_path_chat(path);
    return method == "POST" && !chat.empty() && (path == "/chat/" + chat || path == "/chat/" + chat + "/queue");
}

std::string phone_refusal(const PhoneGrant& grant, const std::string& method, const std::string& path, const std::string& chat) {
    if (phone_path_terminal(method, path))
        return grant.terminal ? "" : kTerminal;
    // The empty session its shells live in.
    if (grant.terminal && method == "POST" && path == "/chats/transient")
        return "";
    if (phone_path_configures(method, path))
        return grant.may_configure() ? "" : kSettings;
    const auto rule = std::find_if(rules().begin(), rules().end(), [&](const Rule& candidate) {
        return method == candidate.method && std::regex_match(path, candidate.path);
    });
    if (rule == rules().end())
        return kOnComputer;
    if (rule->level > grant.level)
        return path.size() > 6 && path.compare(path.size() - 6, 6, "/input") == 0 ? "Answer this on your computer." : kLevel;
    if (!grant.chats)
        return "";
    const std::string named = phone_path_chat(path);
    if (rule->every_chat || (!named.empty() && !grant.may_see(named)) || (path == "/changes" && !grant.may_see(chat)))
        return kHidden;
    return "";
}

std::string phone_body_refusal(const PhoneGrant& grant, const std::string& method, const std::string& path, const std::string& body) {
    const bool sets_agent = method == "PUT" && path == "/chat/" + phone_path_chat(path) + "/agent";
    if (grant.level == PhoneLevel::Full || !(sets_agent || phone_path_writes(method, path)))
        return "";
    const json sent = json::parse(body, nullptr, false);
    if (!sent.is_object())
        return ""; // the route refuses it
    // Not an agent written on the spot, nor a security mode.
    static const std::set<std::string> known{"message",
                                             "publish_transient",
                                             "history_revision",
                                             "agent",
                                             "model",
                                             "reasoning_effort",
                                             "replace_last_user",
                                             "replace_last_user_index",
                                             "replace_last_user_created_at_ms",
                                             "replace_last_user_request_id"};
    for (const auto& entry : sent.items())
        if (!known.count(entry.key()))
            return kLevel;
    // Commands change settings and run the user's scripts, with nobody asked.
    const std::string message = sent.contains("message") && sent["message"].is_string() ? sent["message"].get<std::string>() : "";
    const auto start = message.find_first_not_of(" \t\r\n");
    if (start == std::string::npos || message[start] != '/')
        return "";
    const auto end = message.find_first_of(" \t\r\n", start);
    static const std::set<std::string> harmless{"/compact", "/usage", "/context"};
    return harmless.count(message.substr(start, end == std::string::npos ? end : end - start))
               ? ""
               : "This phone cannot run commands that start with /.";
}

bool lists_chats(const std::string& path) {
    static const std::set<std::string> lists{"/chats", "/chats/search", "/sessions", "/runs", "/sidebar/order"};
    return lists.count(path) > 0;
}

bool filter_phone_chats(const PhoneGrant& grant, json& body) {
    if (!grant.chats)
        return true;
    if (!body.is_object())
        return false;
    const auto named = [](const json& row) -> std::string {
        if (row.is_string())
            return row.get<std::string>();
        if (row.is_object())
            for (const char* key : {"chat", "chat_name", "name"})
                if (row.contains(key) && row[key].is_string())
                    return row[key].get<std::string>();
        return "";
    };
    // An event is about one session, or lists them.
    if (body.contains("type") && !body.contains("runs"))
        return grant.may_see(named(body.contains("run") ? body["run"] : body));
    for (const char* key : {"chats", "sessions", "runs", "results", "matches"}) {
        if (!body.contains(key))
            continue;
        json kept = json::array();
        if (body[key].is_array())
            for (const auto& row : body[key])
                if (grant.may_see(named(row)))
                    kept.push_back(row);
        body[key] = kept;
    }
    // Project folders would name what the rest are about.
    if (body.contains("projects"))
        body["projects"] = json::array();
    return true;
}

} // namespace nebula::http
