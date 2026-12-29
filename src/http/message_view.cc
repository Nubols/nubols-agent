#include "http/message_view.hpp"
#include "util/tool_display.hpp"

#include <sstream>
#include <string>

static std::string legacy_command_name(const json& previous) {
    if (previous.value("role", "") != "user")
        return "";
    const std::string content = previous.value("content", "");
    if (content.empty() || content[0] != '/' || content.find('\n') != std::string::npos)
        return "";
    std::istringstream input(content.substr(1));
    std::string name;
    input >> name;
    return name == "help" || name == "context" || name == "cwd" || name == "effort" || name == "security" || name == "agent" ||
                   name == "safe" || name == "unsafe"
               ? name
               : "";
}

static std::string clean_terminal_text(const std::string& input) {
    std::string output;
    for (size_t i = 0; i < input.size(); ++i) {
        if (input[i] == '\033' && i + 1 < input.size() && input[i + 1] == '[') {
            i += 2;
            while (i < input.size() && !(input[i] >= '@' && input[i] <= '~'))
                ++i;
        } else if (input[i] != '\r')
            output += input[i];
    }
    return output;
}

json collapse_messages_for_api(const json& raw, bool hide_thinking) {
    json out = json::array();
    size_t i = 0;

    auto consume_tools = [&](size_t start) -> size_t {
        json calls = json::array();
        size_t j = start;
        while (j < raw.size()) {
            const std::string role = raw[j].value("role", "");
            // A step's status line sits between its results and the next
            // step's calls; it must not split one run of tool steps in two.
            if (role == "event" && raw[j].value("silent", false)) {
                ++j;
                continue;
            }
            if (role != "tool_use")
                break;

            const std::string name = raw[j].value("name", "");
            const json args = raw[j].value("args", json::object());
            json call = {{"id", raw[j].value("id", "")},
                         {"item_id", raw[j].value("item_id", "")},
                         {"name", name},
                         {"args", args},
                         {"display", tool_display_metadata(name, args)}};
            if (raw[j].contains("created_at_ms"))
                call["created_at_ms"] = raw[j]["created_at_ms"];
            if (j + 1 < raw.size() && raw[j + 1].value("role", "") == "tool_result") {
                call["result"] = raw[j + 1].value("result", json::object());
                if (raw[j + 1].contains("completed_at_ms"))
                    call["completed_at_ms"] = raw[j + 1]["completed_at_ms"];
                j += 2;
            } else {
                j += 1;
            }
            calls.push_back(call);
        }
        if (!calls.empty() && !out.empty()) {
            out.back()["tool_calls"] = calls;
            if (!out.back().contains("created_at_ms") && calls.front().contains("created_at_ms")) {
                out.back()["created_at_ms"] = calls.front()["created_at_ms"];
            }
            if (calls.back().contains("completed_at_ms"))
                out.back()["completed_at_ms"] = calls.back()["completed_at_ms"];
        }
        return j;
    };

    while (i < raw.size()) {
        const size_t start_index = i;
        const size_t output_size = out.size();
        const std::string role = raw[i].value("role", "");
        if ((role == "thinking" && hide_thinking) ||
            (role == "event" &&
             (raw[i].value("silent", false) || (raw[i].value("hook", "") == "workspace" && raw[i].value("passive", false) &&
                                                !raw[i].value("change_id", "").empty())))) {
            ++i;
            continue;
        }
        if (role == "user" || role == "event" || role == "thinking" || role == "command") {
            out.push_back(raw[i]);
            ++i;
        } else if (role == "assistant") {
            const std::string legacy = out.empty() ? "" : legacy_command_name(out.back());
            if (!legacy.empty() && (i + 1 >= raw.size() || raw[i + 1].value("role", "") != "tool_use")) {
                json command = raw[i];
                command["role"] = "command";
                command["command"] = legacy;
                command["format"] = "text";
                command["content"] = clean_terminal_text(raw[i].value("content", ""));
                out.push_back(std::move(command));
            } else {
                out.push_back(raw[i]);
            }
            i = consume_tools(i + 1);
        } else if (role == "tool_use") {
            json assistant = {{"role", "assistant"}, {"content", ""}};
            if (raw[i].contains("created_at_ms"))
                assistant["created_at_ms"] = raw[i]["created_at_ms"];
            out.push_back(std::move(assistant));
            i = consume_tools(i);
        } else {
            ++i;
        }
        if (out.size() > output_size) {
            out.back()["history_start_index"] = start_index;
            out.back()["history_end_index"] = i - 1;
        }
    }

    // Opaque model continuation data belongs to storage/transport, not the web transcript.
    for (auto& message : out)
        message.erase("responses_state");
    return out;
}

json transcript_for_api(const json& raw, bool hide_thinking) {
    json transcript = json::array();
    for (const auto& source : raw) {
        const auto role = source.value("role", "");
        json row = {{"role", role}};
        auto include = [&](std::initializer_list<const char*> names) {
            for (const auto* name : names)
                if (auto field = source.find(name); field != source.end())
                    row[name] = *field;
        };
        if (role == "user")
            include({"content", "display_content", "steered", "command_input"});
        else if (role == "assistant")
            include({"content", "stopped"});
        else if (role == "thinking" && !hide_thinking)
            include({"content"});
        else if (role == "tool_use")
            include({"name", "id", "item_id", "args"});
        else if (role == "tool_result")
            include({"name", "id", "item_id", "result"});
        else if (role == "shell")
            include({"cmd", "output", "exit_code", "error"});
        else if (role == "command")
            include({"command", "format", "content", "data", "output"});
        else if (role == "event" && !source.value("silent", false) &&
                 !(source.value("hook", "") == "workspace" && source.value("passive", false) &&
                   !source.value("change_id", "").empty()))
            include(
                {"event", "hook", "source", "content", "sender_title", "display_content", "passive", "change_id", "provider_setup"});
        else {
            transcript.push_back({{"role", "event"}, {"silent", true}});
            continue;
        }
        include({"created_at_ms", "completed_at_ms", "request_id"});
        transcript.push_back(std::move(row));
    }
    return transcript;
}

static std::string preview_text(const json& message, size_t limit) {
    std::string text = message.contains("display_content") && message["display_content"].is_string()
                           ? message["display_content"].get<std::string>()
                       : message.contains("content") && message["content"].is_string() ? message["content"].get<std::string>()
                                                                                       : std::string();
    if (text.size() > limit) {
        // Not in the middle of a UTF-8 character.
        while (limit > 0 && (static_cast<unsigned char>(text[limit]) & 0xC0) == 0x80)
            --limit;
        text.resize(limit);
    }
    return text;
}

json outline_of_api_messages(const json& view) {
    json outline = json::array();
    for (const auto& message : view) {
        const std::string role = message.value("role", "");
        if (role == "user" && !message.value("steered", false))
            outline.push_back(
                {{"index", message.value("history_start_index", 0LL)}, {"prompt", preview_text(message, 300)}, {"reply", ""}});
        else if (role == "assistant" && !outline.empty() && outline.back()["reply"].get_ref<const std::string&>().empty())
            outline.back()["reply"] = preview_text(message, 600);
    }
    return outline;
}

json page_of_api_messages(const json& view, size_t limit, long long before, long long after) {
    size_t end = view.size();
    if (before >= 0)
        while (end > 0 && view[end - 1].value("history_start_index", 0LL) >= before)
            --end;
    size_t start = end > limit ? end - limit : 0;
    // A turn's replies are shown under its user message: start the page there.
    // A steered message joins the running turn instead of starting one.
    while (start > 0 && start < end && !(view[start].value("role", "") == "user" && !view[start].value("steered", false)))
        --start;
    while (start < end && view[start].value("history_start_index", 0LL) < after)
        ++start;
    json messages = json::array();
    for (size_t i = start; i < end; ++i)
        messages.push_back(view[i]);
    json page = {{"messages", std::move(messages)}, {"has_more", start > 0}};
    page["first_index"] = start < end ? view[start].value("history_start_index", 0LL) : (before >= 0 ? before : 0LL);
    return page;
}
