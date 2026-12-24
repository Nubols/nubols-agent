#include "http/chat_view_cache.hpp"
#include "http/message_view.hpp"

#include <cstdlib>
#include <iostream>
#include <string>

namespace {

void require(bool condition, const std::string& message) {
    if (condition)
        return;
    std::cerr << "FAIL: " << message << "\n";
    std::exit(1);
}

} // namespace

int main() {
    json raw = json::array(
        {{{"role", "user"}, {"content", "hello"}, {"created_at_ms", 1000}},
         {{"role", "tool_use"}, {"name", "read_file"}, {"id", "call-1"}, {"args", {{"path", "README.md"}}}, {"created_at_ms", 1100}},
         {{"role", "tool_result"},
          {"name", "read_file"},
          {"id", "call-1"},
          {"result", {{"ok", true}}},
          {"created_at_ms", 1100},
          {"completed_at_ms", 1400}},
         {{"role", "assistant"}, {"content", "done"}, {"created_at_ms", 1500}, {"completed_at_ms", 1700}}});

    raw.back()["responses_state"] = {{"items", json::array({{{"encrypted_content", "opaque"}}})}};
    json view = collapse_messages_for_api(raw);
    const auto transcript = transcript_for_api(raw, false);
    require(transcript.size() == raw.size() && transcript[1]["role"] == "tool_use" && transcript[2]["role"] == "tool_result",
            "transcript retains separate calls and results at their history indices");
    require(transcript[1]["args"] == raw[1]["args"] && transcript[2]["result"] == raw[2]["result"],
            "transcript retains call arguments and results");
    require(transcript.dump().find("responses_state") == std::string::npos, "transcript excludes continuation data");
    auto redacted = transcript_for_api(
        json::array({{{"role", "user"}, {"content", "prompt"}, {"display_content", "visible"}, {"harness", "private"}},
                     {{"role", "thinking"}, {"content", "private"}},
                     {{"role", "event"}, {"silent", true}, {"content", "private"}},
                     {{"role", "event"}, {"hook", "workspace"}, {"passive", true}, {"change_id", "private"}, {"content", "private"}},
                     {{"role", "shell"}, {"cmd", "pwd"}, {"output", "/tmp"}, {"exit_code", 0}, {"context", "private"}},
                     {{"role", "assistant"}, {"stopped", true}, {"content", "partial"}}}),
        true);
    require(redacted.size() == 6 && redacted[0]["display_content"] == "visible" && redacted[4]["cmd"] == "pwd" &&
                redacted[4]["output"] == "/tmp" && redacted[5]["stopped"] == true,
            "transcript keeps shell and partial answers");
    require(redacted.dump().find("private") == std::string::npos && redacted[1]["silent"] == true && redacted[2]["silent"] == true &&
                redacted[3]["silent"] == true,
            "silent placeholders preserve positions only");
    require(view.dump().find("responses_state") == std::string::npos, "private continuation state stays out of UI responses");
    require(view.size() == 3, "tool activity collapses into an assistant message");
    require(view[0].value("created_at_ms", 0LL) == 1000, "user timestamp survives the API projection");
    require(view[1].value("created_at_ms", 0LL) == 1100 && view[1].value("completed_at_ms", 0LL) == 1400,
            "tool timing becomes assistant turn timing");
    require(view[1]["tool_calls"][0].value("created_at_ms", 0LL) == 1100 &&
                view[1]["tool_calls"][0].value("completed_at_ms", 0LL) == 1400,
            "tool timing remains available to the web transcript");
    require(view[2].value("created_at_ms", 0LL) == 1500 && view[2].value("completed_at_ms", 0LL) == 1700,
            "assistant timestamp survives the API projection");

    json events = json::array({{{"role", "event"},
                                {"hook", "workspace"},
                                {"passive", true},
                                {"change_id", "change-1"},
                                {"trigger", "revert"},
                                {"content", "legacy revert"}},
                               {{"role", "event"},
                                {"hook", "workspace"},
                                {"passive", true},
                                {"change_id", "change-1"},
                                {"trigger", "revert"},
                                {"silent", true},
                                {"content", "new revert"}},
                               {{"role", "event"}, {"hook", "gmail"}, {"content", "new mail"}}});
    json visible = collapse_messages_for_api(events);
    require(visible.size() == 1 && visible[0].value("content", "") == "new mail",
            "workspace change notices stay out of chat without hiding other hooks");
    json command = collapse_messages_for_api(json::array({{{"role", "user"}, {"content", "/context"}, {"command_input", true}},
                                                          {{"role", "command"},
                                                           {"command", "context"},
                                                           {"format", "context"},
                                                           {"content", "Context snapshot"},
                                                           {"data", {{"limit", 100000}}}}}));
    require(command.size() == 2 && command[1].value("role", "") == "command" && command[1]["data"].value("limit", 0) == 100000,
            "structured command output survives the chat API projection");
    json legacy = collapse_messages_for_api(
        json::array({{{"role", "user"}, {"content", "/context"}}, {{"role", "assistant"}, {"content", "\033[90mContext\033[0m"}}}));
    require(legacy[1].value("role", "") == "command" && legacy[1].value("content", "") == "Context",
            "previous terminal-formatted command replies render as clean command results");

    const json reasoning =
        json::array({{{"role", "thinking"}, {"content", "Let me think"}}, {{"role", "assistant"}, {"content", "Answer"}}});
    require(collapse_messages_for_api(reasoning).size() == 2 && collapse_messages_for_api(reasoning, true).size() == 1 &&
                collapse_messages_for_api(reasoning, true)[0]["role"] == "assistant",
            "hidden thinking is left out of the chat history");

    const json status = {{"role", "event"}, {"event", "status"}, {"silent", true}, {"content", "[status] step 1"}};
    const json steps = json::array({{{"role", "user"}, {"content", "go"}},
                                    {{"role", "tool_use"}, {"id", "a"}, {"name", "bash"}, {"args", {{"cmd", "ls"}}}},
                                    {{"role", "tool_result"}, {"id", "a"}, {"result", {{"output", "x"}}}},
                                    status,
                                    {{"role", "tool_use"}, {"id", "b"}, {"name", "bash"}, {"args", {{"cmd", "pwd"}}}},
                                    {{"role", "tool_result"}, {"id", "b"}, {"result", {{"output", "/"}}}},
                                    status,
                                    {{"role", "assistant"}, {"content", "Done"}}});
    const json grouped = collapse_messages_for_api(steps);
    require(grouped.size() == 3 && grouped[1]["tool_calls"].size() == 2 && grouped[2].value("content", "") == "Done",
            "status lines between tool steps keep the steps in one assistant message");

    // Paging: 3 turns of user + assistant, history indexes 0..5.
    json turns = json::array();
    for (int turn = 0; turn < 3; ++turn) {
        turns.push_back({{"role", "user"}, {"content", "q" + std::to_string(turn)}, {"history_start_index", turn * 2}});
        turns.push_back({{"role", "assistant"}, {"content", "a" + std::to_string(turn)}, {"history_start_index", turn * 2 + 1}});
    }
    const json last = page_of_api_messages(turns, 2);
    require(last["messages"].size() == 2 && last["messages"][0]["content"] == "q2" && last.value("has_more", false) &&
                last.value("first_index", -1) == 4,
            "the latest page is the newest messages");
    const json widened = page_of_api_messages(turns, 1);
    require(widened["messages"].size() == 2 && widened["messages"][0]["content"] == "q2",
            "a page widens back to its turn's user message");
    const json older = page_of_api_messages(turns, 2, last.value("first_index", 0LL));
    require(older["messages"].size() == 2 && older["messages"][0]["content"] == "q1" && older.value("first_index", -1) == 2 &&
                older.value("has_more", false),
            "before returns the page before it");
    const json first = page_of_api_messages(turns, 10, 2);
    require(first["messages"].size() == 2 && !first.value("has_more", true) && first.value("first_index", -1) == 0,
            "the first page has no more");
    json described = turns;
    described[2]["content"] = std::string(299, 'x') + "\u00e9 and more";
    described.push_back({{"role", "user"}, {"content", "aside"}, {"steered", true}, {"history_start_index", 6}});
    const json outline = outline_of_api_messages(described);
    require(outline.size() == 3 && outline[0]["prompt"] == "q0" && outline[0]["reply"] == "a0" && outline[2].value("index", -1) == 4,
            "the outline lists every prompt with its answer, without steered messages");
    require(outline[1]["prompt"] == std::string(299, 'x') && !outline[1].dump().empty(),
            "an outline text is not cut inside a character");
    json steered = turns;
    steered[4]["steered"] = true;
    require(page_of_api_messages(steered, 1)["messages"][0]["content"] == "q1", "a steered message does not start a page");

    // A tool title is cut at a byte limit, never inside a character.
    for (int filler = 80; filler < 96; ++filler) {
        const std::string command =
            "echo " + std::string(static_cast<size_t>(filler), 'x') + "\u00e9\u00e9\U0001F600\u00e9\u00e9\u00e9\u00e9";
        const json tools =
            collapse_messages_for_api(json::array({{{"role", "tool_use"}, {"name", "bash"}, {"args", {{"command", command}}}}}));
        require(!tools.dump().empty(), "a long tool title stays valid text");
    }

    nebula::http::ChatViewCache cache(40);
    nebula::platform::FileStamp saved, changed;
    changed.size = 1;
    cache.put("a", saved, "1234567890");
    require(cache.get("a", saved) == "1234567890", "an unchanged chat is answered from the cache");
    require(!cache.get("a", changed) && !cache.get("a", saved), "a changed chat drops its answer");
    cache.put("large", saved, std::string(11, 'x'));
    require(!cache.get("large", saved), "one large answer does not take the whole cache");
    for (const char* key : {"a", "b", "c", "d"})
        cache.put(key, saved, "1234567890");
    cache.get("a", saved);
    cache.put("e", saved, "1234567890");
    require(cache.get("a", saved) && !cache.get("b", saved) && cache.get("e", saved), "the least recently used answer goes first");

    std::cout << "PASS: timestamped API message projection\n";
    return 0;
}
