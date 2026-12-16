// send_message: one session tells another something. The target gets it as a
// notice, like a finished background terminal: a running turn reads it before
// its next step; an idle session starts a turn for it.

#include "runtime/execution/session_notices.hpp"
#include "session/chat_registry.hpp"
#include "session/chat_title.hpp"
#include "session/session.hpp"
#include "tools/registry.hpp"

#include <algorithm>
#include <atomic>
#include <cctype>

namespace {
std::string lowered(std::string text) {
    std::transform(text.begin(), text.end(), text.begin(), [](unsigned char ch) {
        return static_cast<char>(std::tolower(ch));
    });
    return text;
}

std::string trimmed(const std::string& text) {
    const auto begin = text.find_first_not_of(" \t\r\n");
    if (begin == std::string::npos)
        return "";
    return text.substr(begin, text.find_last_not_of(" \t\r\n") - begin + 1);
}

// What the sidebar shows for a session.
std::string visible_title(const std::string& chat) {
    const auto meta = load_session_meta(chat);
    return display_chat_title(meta.display_name.empty() ? chat : meta.display_name);
}

// Names compared without case, and with spaces read as underscores: the
// sidebar shows "EC Math" for the session named "EC_Math".
std::string comparable(const std::string& name) {
    std::string out = lowered(trimmed(name));
    std::replace(out.begin(), out.end(), ' ', '_');
    return out;
}

struct Resolved {
    std::string chat;
    std::vector<std::string> candidates;
};

// The session the model meant: its exact name, or the title the user sees.
Resolved resolve_session(const std::string& wanted) {
    if (chat_exists(wanted))
        return {wanted, {}};
    const std::string key = comparable(wanted);
    std::vector<std::string> matches, related;
    for (const auto& chat : list_chats()) {
        if (is_transient_chat(chat))
            continue;
        const std::string title = visible_title(chat);
        if (comparable(chat) == key || comparable(title) == key || comparable(display_chat_title(chat)) == key)
            matches.push_back(chat);
        else if (!key.empty() && (comparable(chat).find(key) != std::string::npos || comparable(title).find(key) != std::string::npos))
            related.push_back(chat);
    }
    if (matches.size() == 1)
        return {matches.front(), {}};
    auto& candidates = matches.empty() ? related : matches;
    if (candidates.size() > 10)
        candidates.resize(10);
    return {"", candidates};
}

json run(const json& args, const ToolContext& context) {
    const std::string from = context.session_name;
    if (from.empty())
        return {{"error", "send_message needs a session to send from"}};
    const std::string wanted = trimmed(args.value("session", ""));
    const std::string message = trimmed(args.value("message", ""));
    if (wanted.empty())
        return {{"error", "session is required"}};
    if (message.empty())
        return {{"error", "message is required"}};

    const auto target = resolve_session(wanted);
    if (target.chat.empty()) {
        json error = {{"error", target.candidates.empty() ? "No session named \"" + wanted + "\""
                                                          : "\"" + wanted + "\" matches more than one session, or none exactly"}};
        if (!target.candidates.empty())
            error["did_you_mean"] = target.candidates;
        return error;
    }
    if (target.chat == from)
        return {{"error", "A session cannot send a message to itself"}};

    static std::atomic<unsigned long long> serial{0};
    const std::string key = "message:" + from + "#" + std::to_string(message_timestamp_ms()) + "-" + std::to_string(++serial);
    const std::string sender = visible_title(from);
    std::string content = "Message from session \"" + sender + "\"\n" + message + "\n\n" + "Sent by session \"" + from +
                          "\". If you have the send_message tool, you can reply with it to that session.";
    post_session_notice(
        target.chat,
        {{"role", "event"}, {"event", "message"}, {"source", key}, {"from", from}, {"ok", true}, {"content", std::move(content)}});
    return {{"ok", true}, {"session", target.chat}, {"title", visible_title(target.chat)}};
}
} // namespace

void register_send_message_tool() {
    register_tool({"send_message",
                   "Send a message to another session. It arrives there like a hook: the session reads it between its steps, or "
                   "starts a turn for it when idle, and learns which session sent it so it can reply with this tool. Nothing comes "
                   "back from the call itself; a reply, if any, arrives later as a message to this session.\n\n"
                   "`session` is the session's name, which is not always the title the user sees in the sidebar. A name is made "
                   "once, from the session's first title: spaces become underscores, the characters < > : \" / \\ | ? * % _ "
                   "become %XX codes, and _2, _3... is added when the name is taken. Renaming a session later changes only its "
                   "title. For example:\n"
                   "- first titled \"EC Math\": name EC_Math\n"
                   "- first titled \"Q3 Report: EU/US sales\": name Q3_Report%3A_EU%2FUS_sales\n"
                   "- a second session first titled \"EC Math\": name EC_Math_2 (both may show \"EC Math\")\n"
                   "- EC_Math renamed to \"Calculus Homework\": still named EC_Math, shown as \"Calculus Homework\"\n"
                   "Pass the title exactly as the user wrote it (\"Calculus Homework\"), or the name if you know it (from "
                   "list_sessions, or a message's sender): either is matched, without regard to case. If the session is not "
                   "found, or two sessions share that title, the error lists the candidates by name; ask the user which one "
                   "rather than guessing.",
                   {{"type", "object"},
                    {"properties",
                     {{"session",
                       {{"type", "string"},
                        {"description", "The target session's name, or its visible title (\"Calculus Homework\" or \"EC_Math\")."}}},
                      {"message", {{"type", "string"}, {"description", "What to tell that session."}}}}},
                    {"required", {"session", "message"}}},
                   run});
}

// list_sessions: the names send_message takes. Comes with send_message.
namespace {
json list_sessions(const json& args, const ToolContext& context) {
    const bool all = args.value("all", false);
    ChatSelection selection;
    selection.current = context.session_name;
    selection.saved_only = true;
    selection.recent_first = true;
    if (!all) {
        const auto location = session_location(context.session_name);
        selection.project = location.project_root.empty() ? location.cwd : location.project_root;
        if (selection.project.empty())
            return {{"error", "This session has no project folder; list all sessions instead"}};
    }
    json names = json::array();
    for (const auto& entry : select_chats(selection))
        if (entry.name != context.session_name && entry.kind != "subagent" && !entry.transient)
            names.push_back(entry.name);
    json out = {{"sessions", std::move(names)}};
    if (!all)
        out["project"] = selection.project;
    return out;
}
} // namespace

void register_list_sessions_tool() {
    register_tool({"list_sessions",
                   "List the names of other sessions, most recent first, to send one a message with send_message. These are "
                   "names, not the titles shown in the sidebar (see send_message: a session renamed to \"Calculus Homework\" may "
                   "be named EC_Math). Subagent sessions and this session are left out.",
                   {{"type", "object"},
                    {"properties",
                     {{"all",
                       {{"type", "boolean"},
                        {"description", "true: every session. false (default): only sessions in this session's project."}}}}}},
                   list_sessions});
}
