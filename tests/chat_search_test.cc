#include "session/chat_registry.hpp"
#include "session/chat_search.hpp"
#include "session/session.hpp"
#include <cstdlib>
#include <filesystem>
#include <iostream>
#include <stdexcept>

void check(bool value, const char* message) {
    if (!value)
        throw std::runtime_error(message);
}
int main() {
    namespace fs = std::filesystem;
    char pattern[] = "/tmp/nubols-search-test-XXXXXX";
    const char* dir = mkdtemp(pattern);
    check(dir != nullptr, "temporary home");
    setenv("HOME", dir, 1);
    fs::current_path(dir);
    fs::create_directories(fs::path(dir) / ".nubols");
    fs::create_directories(fs::path(dir) / "redis-lab");
    save_chat("one", json::array({{{"role", "assistant"}, {"content", "Redis is ready on localhost:6379."}}}));
    save_chat("two", json::array({{{"role", "user"}, {"content", "Hello"}}, {{"role", "tool_result"}, {"content", "SECRET_TOKEN"}}}));
    SessionMeta meta;
    meta.display_name = "Redis rollout";
    save_session_meta("two", meta);
    std::string resolved, error;
    check(save_session_cwd("one", "redis-lab", resolved, error), "project cwd");
    auto result = search_chats("REDIS", 1, 0);
    check(result["total"] == 2 && result["total_chats"] == 2, "real matching and total counts");
    check(result["chats"][0]["name"] == "two", "title outranks project and message");
    check(search_chats("redis", 1, 1)["chats"][0]["name"] == "one", "server pagination");
    check(search_chats("localhost 6379")["total"] == 1, "all terms required");
    check(search_chats("SECRET_TOKEN")["total"] == 0, "tool content not indexed");
    check(search_chats("6379")["chats"][0]["snippet"].get<std::string>().find("localhost:6379") != std::string::npos,
          "matching snippet");
    save_chat("one", json::array({{{"role", "assistant"}, {"content", "PostgreSQL deployed."}}}));
    check(search_chats("6379")["total"] == 0 && search_chats("postgresql")["total"] == 1, "changed transcript refreshed");
    // A save that was cut short is still searched up to the damage.
    save_chat("cut", json::array({{{"role", "user"}, {"content", "cutneedle first"}}, {{"role", "assistant"}, {"content", "lost"}}}));
    const auto cut = fs::path(dir) / ".nubols/chats/cut.json";
    fs::resize_file(cut, fs::file_size(cut) - 12);
    fs::remove(cut.string() + ".bak");
    const auto found = search_chats("cutneedle");
    check(found["total"] == 1 && found["chats"][0]["snippet"] == "cutneedle first", "damaged transcript searched");
    check(delete_chat("cut"), "delete the damaged chat");
    meta.display_name = "New title";
    save_session_meta("two", meta);
    check(search_chats("rollout")["total"] == 0, "title metadata refreshed");
    check(rename_chat("two", "renamed"), "rename");
    check(search_chats("renamed")["total"] == 1, "renamed chat indexed");
    check(delete_chat("renamed"), "delete");
    check(search_chats("")["total_chats"] == 1, "deleted chat removed");
    save_chat("family-parent", json::array({{{"role", "user"}, {"content", "parentneedle"}}}));
    save_chat("family-child", json::array({{{"role", "assistant"}, {"content", "childneedle"}}}));
    save_chat("family-sibling", json::array({{{"role", "assistant"}, {"content", "unrelated answer"}}}));
    SessionMeta child;
    child.kind = "subagent";
    child.parent_chat = "family-parent";
    child.status = "done";
    child.terminal = true;
    save_session_meta("family-child", child);
    child.terminal = false;
    child.status = "working";
    save_session_meta("family-sibling", child);
    for (const auto& query : {"parentneedle", "childneedle"}) {
        const auto family = search_chats(query);
        check(family["total"] == 3, "a parent or child match includes the entire family");
        check(family["chats"][0]["name"] == "family-parent", "the parent precedes its children");
        check(family["chats"][1]["name"] == "family-child" && family["chats"][1]["terminal"] == true,
              "completed children are searchable");
        check(family["chats"][2]["name"] == "family-sibling", "nonmatching siblings remain visible");
        check(search_chats(query, 1, 1)["chats"][0]["name"] == "family-child", "family pagination is stable");
    }
    bool completed_visible = false;
    for (const auto& entry : chat_registry_snapshot())
        if (entry.name == "family-child")
            completed_visible = entry.terminal && entry.parent_chat == "family-parent";
    check(completed_visible, "the default picker includes completed children");
    fs::current_path("/tmp");
    fs::remove_all(dir);
    std::cout << "PASS: chat search ranking, pagination, metadata, updates and deletion\n";
}
