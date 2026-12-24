#include "agent/subagent.hpp"
#include "config/config.hpp"
#include "runtime/paths.hpp"
#include "session/chat_title.hpp"
#include "session/session.hpp"
#include "util/file_lock.hpp"
#include "util/json_io.hpp"
#include <algorithm>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <set>
#include <signal.h>
#include <sys/wait.h>
#include <thread>
#include <vector>
using namespace std::chrono_literals;
void require(bool value, const char* why) {
    if (!value) {
        std::cerr << "FAIL: " << why << '\n';
        std::exit(1);
    }
}
int main(int argc, char** argv) {
    if (argc == 4 && std::string(argv[1]) == "--lease-holder") {
        nebula::runtime::configure_paths({argv[2], argv[3]});
        ChatLock lease("lease-shared");
        std::cout << "ready\n" << std::flush;
        while (true)
            pause();
    }
    const auto executable = std::filesystem::absolute(argv[0]).string();
    char pattern[] = "/tmp/nubols-persistence-lock-XXXXXX";
    require(mkdtemp(pattern), "temporary home");
    const auto root = std::filesystem::path(pattern);
    const auto old_cwd = std::filesystem::current_path();
    const auto state = root / "state";
    const auto workspace = root / "workspace";
    std::filesystem::create_directories(workspace / ".nubols");
    setenv("HOME", pattern, 1);
    nebula::runtime::configure_paths({workspace.string(), state.string()});
    std::filesystem::current_path(workspace);
    save_config({{"count", 0}, {"keep", "global"}});
    require(nebula::json_io::atomic_write_json((workspace / ".nubols/config.json").string(), {{"project_only", true}}),
            "project fixture");
    require(load_config().value("project_only", false), "merged config cache primed before fork");
    std::vector<pid_t> children;
    for (int writer = 0; writer < 4; ++writer) {
        const pid_t pid = fork();
        require(pid >= 0, "writer fork");
        if (pid == 0) {
            for (int i = 0; i < 25; ++i) {
                update_config([&](json& cfg) {
                    int count = cfg.value("count", 0);
                    std::this_thread::sleep_for(1ms); // expose an unprotected RMW
                    cfg["count"] = count + 1;
                    cfg["writer" + std::to_string(writer)] = i;
                });
                if (writer == 0)
                    save_session_auto_compact("shared", true);
                if (writer == 1)
                    save_session_hooks_paused("shared", true);
                if (writer == 2)
                    save_session_numeric_settings("shared", {{"scroll_chat_on_turn_end", true}});
                if (writer == 3)
                    save_session_numeric_settings("shared", {{"token_budget_tokens", 250000}});
            }
            _exit(0);
        }
        children.push_back(pid);
    }
    for (pid_t child : children) {
        int status = 0;
        require(waitpid(child, &status, 0) == child && WIFEXITED(status) && WEXITSTATUS(status) == 0, "concurrent writer completes");
    }
    const auto cfg = nebula::json_io::load_object((state / "config.json").string());
    require(cfg["count"] == 100 && cfg["keep"] == "global", "no lost config increments");
    require(!cfg.contains("project_only"), "project settings are not copied to global");
    for (int writer = 0; writer < 4; ++writer)
        require(cfg["writer" + std::to_string(writer)] == 24, "independent config fields retained");
    const auto session = nebula::json_io::load_object((state / "chats/shared.session").string());
    require(session["auto_compact"] == true && session["hooks_paused"] == true && session["scroll_chat_on_turn_end"] == true &&
                session["token_budget_tokens"] == 250000,
            "concurrent session fields retained");
    children.clear();
    for (int writer = 0; writer < 4; ++writer) {
        const auto child = fork();
        require(child >= 0, "selector writer fork");
        if (child == 0) {
            for (int i = 0; i < 20; ++i) {
                save_session_filter("selectors", writer % 2 ? "mcps" : "skills",
                                    std::vector<std::string>{writer % 2 ? "peer-mcp" : "peer-skill"});
                add_session_loaded_mcp("selectors", "server-" + std::to_string(writer));
            }
            _exit(0);
        }
        children.push_back(child);
    }
    for (auto child : children) {
        int status = 0;
        waitpid(child, &status, 0);
        require(WIFEXITED(status) && WEXITSTATUS(status) == 0, "selector writer completes");
    }
    const auto filters = load_session_filters("selectors");
    require(filters["skills"] == json::array({"peer-skill"}) && filters["mcps"] == json::array({"peer-mcp"}),
            "independent selector writes preserve both peer selections");
    const auto loaded = load_session_loaded_mcps("selectors");
    require(std::set<std::string>(loaded.begin(), loaded.end()).size() == 4 && loaded.size() == 4,
            "concurrent MCP loading retains every unique server");

    // Initial publication competes for the whole namespace, not just .json.
    save_session_reasoning_effort("settings-only", "high");
    const auto occupied = nebula::json_io::load_object((state / "chats/settings-only.session").string());
    bool initial_conflict = false;
    try {
        create_chat_snapshot("settings-only", json::array(), {{"reasoning_effort", "low"}});
    } catch (const ChatHistoryConflict&) {
        initial_conflict = true;
    }
    require(initial_conflict && !chat_exists("settings-only") &&
                nebula::json_io::load_object((state / "chats/settings-only.session").string()) == occupied,
            "new-chat initialization preserves an occupied settings-only name");
    require(chat_namespace_exists("settings-only") && sanitize_chat_title("settings-only") != "settings-only",
            "title discovery skips names occupied only by settings");
    std::filesystem::create_symlink(state / "missing-target", state / "chats/dangling-name.session");
    require(chat_namespace_exists("dangling-name"), "dangling namespace symlink counts as occupied");
    initial_conflict = false;
    try {
        create_chat_snapshot("dangling-name", json::array());
    } catch (const ChatHistoryConflict&) {
        initial_conflict = true;
    }
    require(initial_conflict && std::filesystem::is_symlink(state / "chats/dangling-name.session"),
            "creation never replaces an existing dangling namespace entry");
    require(nebula::json_io::atomic_write_json((state / "chats/backup-only.session.bak").string(), {{"model", "keep"}}),
            "backup-only namespace fixture");
    initial_conflict = false;
    try {
        create_chat_snapshot("backup-only", json::array());
    } catch (const ChatHistoryConflict&) {
        initial_conflict = true;
    }
    require(initial_conflict && nebula::json_io::load_object((state / "chats/backup-only.session.bak").string())["model"] == "keep",
            "initialization preserves an occupied recovery-backup namespace");
    bool invalid_name = false;
    try {
        create_chat_snapshot("../outside", json::array());
    } catch (const std::invalid_argument&) {
        invalid_name = true;
    }
    require(invalid_name && !std::filesystem::exists(state / "outside.json"), "initial names cannot escape chat storage");
    children.clear();
    for (int writer = 0; writer < 2; ++writer) {
        const auto child = fork();
        require(child >= 0, "initial state writer fork");
        if (child == 0) {
            try {
                create_chat_snapshot("paired-create", json::array({{{"role", "user"}, {"content", std::to_string(writer)}}}),
                                     {{"model", std::to_string(writer)}, {"reasoning_effort", "high"}});
                _exit(0);
            } catch (const ChatHistoryConflict&) {
                _exit(2);
            }
        }
        children.push_back(child);
    }
    int created = 0, rejected_creations = 0;
    for (auto child : children) {
        int status = 0;
        waitpid(child, &status, 0);
        require(WIFEXITED(status), "initial state writer completes");
        if (WEXITSTATUS(status) == 0)
            ++created;
        else if (WEXITSTATUS(status) == 2)
            ++rejected_creations;
        else
            require(false, "unexpected creation error");
    }
    require(created == 1 && rejected_creations == 1, "only one initial state publisher wins");
    require(load_chat("paired-create").at(0).at("content") == load_session_runtime("paired-create").at("model"),
            "history and settings belong to the same initial publisher");
    save_session_reasoning_effort("paired-create", "low");
    initial_conflict = false;
    try {
        create_chat_snapshot("paired-create", json::array(), {{"reasoning_effort", "high"}});
    } catch (const ChatHistoryConflict&) {
        initial_conflict = true;
    }
    require(initial_conflict && load_session_runtime("paired-create")["reasoning_effort"] == "low",
            "repeated initial publication cannot overwrite peer edits");
    const auto transient = new_transient_chat_id();
    save_session_numeric_settings(transient, {{"token_budget_tokens", 250000}, {"conversation_screen", true}});
    save_session_hooks_paused(transient, true);
    save_session_compaction(transient, {{"summary", "keep this"}});
    create_chat_snapshot("transient-promotion", json::array(), json::object(), transient);
    require(load_session_runtime("transient-promotion")["conversation_screen"] == true &&
                load_session_runtime("transient-promotion")["token_budget_tokens"] == 250000 &&
                load_session_hooks_paused("transient-promotion") &&
                load_session_compaction("transient-promotion")["summary"] == "keep this",
            "initial publication carries transient configuration and compact state");
    discard_transient_session_state(transient);

    create_chat_snapshot("metadata-race", json::array(), {{"kind", "subagent"}, {"parent_chat", "parent"}, {"purpose", "original"}});
    children.clear();
    for (int writer = 0; writer < 3; ++writer) {
        const auto child = fork();
        require(child >= 0, "metadata field writer fork");
        if (child == 0) {
            for (int i = 0; i < 20; ++i) {
                const auto result = update_session_meta("metadata-race", [&](SessionMeta& meta) {
                    std::this_thread::sleep_for(1ms);
                    if (writer == 0)
                        meta.display_name = "peer title";
                    if (writer == 1)
                        meta.summary = "peer summary";
                    if (writer == 2)
                        meta.status = "working";
                });
                if (!result)
                    _exit(3);
            }
            _exit(0);
        }
        children.push_back(child);
    }
    for (auto child : children) {
        int status = 0;
        waitpid(child, &status, 0);
        require(WIFEXITED(status) && WEXITSTATUS(status) == 0, "metadata field writer completes");
    }
    auto metadata = load_session_meta("metadata-race");
    require(metadata.display_name == "peer title" && metadata.summary == "peer summary" && metadata.status == "working" &&
                metadata.parent_chat == "parent" && metadata.purpose == "original",
            "concurrent metadata fields retain peer values and ownership");
    children.clear();
    for (int writer = 0; writer < 2; ++writer) {
        const auto child = fork();
        require(child >= 0, "terminal transition writer fork");
        if (child == 0) {
            bool claimed = false;
            update_session_meta("metadata-race", [&](SessionMeta& meta) {
                if (meta.terminal)
                    return;
                meta.status = "done";
                meta.terminal = true;
                stamp_subagent_completion(meta);
                claimed = true;
            });
            _exit(claimed ? 0 : 2);
        }
        children.push_back(child);
    }
    int transitions = 0;
    for (auto child : children) {
        int status = 0;
        waitpid(child, &status, 0);
        require(WIFEXITED(status) && (WEXITSTATUS(status) == 0 || WEXITSTATUS(status) == 2), "terminal transition writer completes");
        if (WEXITSTATUS(status) == 0)
            ++transitions;
    }
    metadata = load_session_meta("metadata-race");
    require(transitions == 1 && metadata.terminal && !metadata.completion_id.empty() && metadata.display_name == "peer title",
            "terminal transition is claimed once without erasing title");
    bool rejected_metadata = false;
    try {
        update_session_meta("metadata-race", [](SessionMeta& meta) {
            meta.display_name = "invalid";
            throw std::runtime_error("reject");
        });
    } catch (const std::runtime_error&) {
        rejected_metadata = true;
    }
    require(rejected_metadata && load_session_meta("metadata-race").display_name == "peer title",
            "rejected metadata mutation leaves persisted state intact");
    require(rename_chat("metadata-race", "metadata-renamed"), "metadata owner rename");
    require(!update_session_meta("metadata-race",
                                 [](SessionMeta& meta) {
                                     meta.summary = "stale";
                                 }) &&
                !chat_namespace_exists("metadata-race"),
            "stale metadata cannot recreate renamed settings");
    require(delete_chat("metadata-renamed"), "metadata owner delete");
    require(!update_session_meta("metadata-renamed",
                                 [](SessionMeta& meta) {
                                     meta.summary = "stale";
                                 }) &&
                !chat_namespace_exists("metadata-renamed"),
            "stale metadata cannot recreate deleted settings");

    int lease_ready[2];
    require(pipe(lease_ready) == 0, "turn lease barrier");
    const auto lease_holder = fork();
    require(lease_holder >= 0, "turn lease holder fork");
    if (lease_holder == 0) {
        close(lease_ready[0]);
        dup2(lease_ready[1], STDOUT_FILENO);
        close(lease_ready[1]);
        execl(executable.c_str(), executable.c_str(), "--lease-holder", workspace.c_str(), state.c_str(), nullptr);
        _exit(3);
    }
    close(lease_ready[1]);
    char lease_signal[6];
    require(read(lease_ready[0], lease_signal, sizeof(lease_signal)) == 6, "exec process acquired turn lease");
    close(lease_ready[0]);
    {
        ChatLock independent("lease-independent");
        require(independent.owns_lock(), "other chats remain independent");
    }
    std::atomic<bool> stop_waiting{false};
    std::thread stop_thread([&] {
        std::this_thread::sleep_for(100ms);
        stop_waiting.store(true);
    });
    const auto wait_started = std::chrono::steady_clock::now();
    {
        ChatLock waiting("lease-shared", [&] {
            return stop_waiting.load();
        });
        require(!waiting.owns_lock(), "queued foreign turn cancels without acquiring ownership");
    }
    stop_thread.join();
    require(std::chrono::steady_clock::now() - wait_started < 2s, "foreign lease wait cancellation is bounded");
    kill(lease_holder, SIGKILL);
    waitpid(lease_holder, nullptr, 0);
    {
        ChatLock recovered("lease-shared");
        require(recovered.owns_lock(), "process death releases turn ownership");
    }
    require(std::filesystem::exists(state / "chats/.lease-shared.turn.lock"), "turn lease sidecar remains stable");

    const auto lock_target = (root / "crash-state").string();
    int ready[2];
    require(pipe(ready) == 0, "holder barrier");
    const pid_t holder = fork();
    require(holder >= 0, "holder fork");
    if (holder == 0) {
        close(ready[0]);
        nebula::persistence::FileLock lock(lock_target);
        require(write(ready[1], "x", 1) == 1, "holder ready");
        while (true)
            pause();
    }
    close(ready[1]);
    char marker = 0;
    require(read(ready[0], &marker, 1) == 1, "holder acquired lock");
    close(ready[0]);
    bool timed_out = false;
    try {
        nebula::persistence::FileLock lock(lock_target, 30ms);
    } catch (const std::system_error& error) {
        timed_out = error.code().value() == ETIMEDOUT;
    }
    require(timed_out, "held lock has bounded acquisition");
    kill(holder, SIGKILL);
    require(waitpid(holder, nullptr, 0) == holder, "holder reaped");
    { nebula::persistence::FileLock recovered(lock_target, 100ms); }
    require(std::filesystem::exists(lock_target + ".lock"), "sidecar inode retained after release");
    std::filesystem::create_symlink(root / "victim", root / "symlink.lock");
    bool rejected = false;
    try {
        nebula::persistence::FileLock lock((root / "symlink").string());
    } catch (const std::system_error&) {
        rejected = true;
    }
    require(rejected && !std::filesystem::exists(root / "victim"), "symlink lock is not followed");
    std::filesystem::current_path(old_cwd);

    update_chat("absent-noop", [](json&) {});
    require(!chat_exists("absent-noop"), "passive no-op does not create an empty chat");
    auto initial_history = load_chat_snapshot("history");
    require(initial_history.revision == "missing" && initial_history.messages.empty(), "missing history snapshot");
    initial_history.revision =
        save_chat_snapshot("history", json::array({{{"role", "user"}, {"content", "Initial"}}}), initial_history.revision);
    int winners = 0, stale_writers = 0;
    children.clear();
    for (int writer = 0; writer < 2; ++writer) {
        const auto pid = fork();
        require(pid >= 0, "history writer fork");
        if (!pid) {
            try {
                auto messages = json::array(
                    {{{"role", "user"}, {"content", "Initial"}}, {{"role", "assistant"}, {"content", std::to_string(writer)}}});
                save_chat_snapshot("history", messages, initial_history.revision);
                _exit(0);
            } catch (const ChatHistoryConflict&) {
                _exit(2);
            } catch (...) {
                _exit(3);
            }
        }
        children.push_back(pid);
    }
    for (auto pid : children) {
        int status;
        require(waitpid(pid, &status, 0) == pid && WIFEXITED(status), "history writer completed");
        winners += WEXITSTATUS(status) == 0;
        stale_writers += WEXITSTATUS(status) == 2;
    }
    require(winners == 1 && stale_writers == 1, "one history writer succeeds and stale peer conflicts");
    const auto winner = load_chat_snapshot("history");
    require(winner.messages.size() == 2, "winning history remains intact");
    try {
        save_chat_snapshot("history", json::array(), initial_history.revision);
        require(false, "stale truncation accepted");
    } catch (const ChatHistoryConflict&) {
    }
    require(load_chat_snapshot("history").revision == winner.revision, "conflict does not mutate history");
    require(winner.messages[0].size() == 2, "revision metadata stays out of messages");

    children.clear();
    for (int writer = 0; writer < 4; ++writer) {
        const auto pid = fork();
        require(pid >= 0, "history mutation writer fork");
        if (!pid) {
            try {
                for (int i = 0; i < 10; ++i)
                    update_chat("history", [&](json& messages) {
                        messages.push_back({{"role", "user"}, {"content", std::to_string(writer) + ":" + std::to_string(i)}});
                    });
                _exit(0);
            } catch (...) {
                _exit(3);
            }
        }
        children.push_back(pid);
    }
    for (auto pid : children) {
        int status;
        require(waitpid(pid, &status, 0) == pid && WIFEXITED(status) && WEXITSTATUS(status) == 0, "history mutation writer completed");
    }
    require(load_chat("history").size() == 42, "concurrent history appends retain every message");
    try {
        save_chat_snapshot("history", winner.messages, winner.revision);
        require(false, "stale save replaced appends");
    } catch (const ChatHistoryConflict&) {
    }
    require(load_chat("history").size() == 42, "stale draft cannot erase concurrent appends");

    children.clear();
    for (int writer = 0; writer < 4; ++writer) {
        const auto pid = fork();
        require(pid >= 0, "subagent creation writer fork");
        if (!pid) {
            try {
                create_subagent_chat("race-child", json::array({{{"role", "user"}, {"content", std::to_string(writer)}}}));
                _exit(0);
            } catch (...) {
                _exit(3);
            }
        }
        children.push_back(pid);
    }
    for (auto pid : children) {
        int status;
        require(waitpid(pid, &status, 0) == pid && WIFEXITED(status) && WEXITSTATUS(status) == 0,
                "subagent creation writer completed");
    }
    std::set<std::string> child_contents;
    for (int i = 1; i <= 4; ++i) {
        const auto name = i == 1 ? std::string("race-child") : "race-child-" + std::to_string(i);
        const auto history = load_chat(name);
        require(history.size() == 1, "every concurrent child has independent history");
        child_contents.insert(history[0]["content"].get<std::string>());
    }
    require(child_contents.size() == 4, "concurrent creation retains every child request");

    for (const auto& name : {"rename-a", "rename-b"}) {
        save_chat(name, json::array({{{"role", "user"}, {"content", "older"}}}));
        save_chat(name, json::array({{{"role", "user"}, {"content", name}}}));
        save_session_numeric_settings(name, {{"token_budget_tokens", name == std::string("rename-a") ? 100000 : 200000}});
    }
    const auto rename_a = load_chat_snapshot("rename-a");
    const auto rename_b = load_chat_snapshot("rename-b");
    children.clear();
    for (const auto& name : {"rename-a", "rename-b"}) {
        const auto pid = fork();
        require(pid >= 0, "rename writer fork");
        if (!pid) {
            try {
                _exit(rename_chat(name, "rename-destination") ? 0 : 2);
            } catch (...) {
                _exit(3);
            }
        }
        children.push_back(pid);
    }
    winners = 0;
    stale_writers = 0;
    for (auto pid : children) {
        int status;
        require(waitpid(pid, &status, 0) == pid && WIFEXITED(status), "rename writer completed");
        winners += WEXITSTATUS(status) == 0;
        stale_writers += WEXITSTATUS(status) == 2;
    }
    require(winners == 1 && stale_writers == 1, "competing renames cannot overwrite the destination");
    const std::string renamed_source = load_chat("rename-destination")[0]["content"];
    const auto expected_budget = renamed_source == "rename-a" ? 100000 : 200000;
    const auto moved_settings = nebula::json_io::load_object((state / "chats/rename-destination.session").string());
    require(moved_settings["token_budget_tokens"] == expected_budget, "rename keeps matching session settings");
    const auto loser = renamed_source == "rename-a" ? "rename-b" : "rename-a";
    require(chat_exists(loser), "losing rename retains its source");
    require(!std::filesystem::exists(state / "chats" / (renamed_source + ".json.bak")), "rename removes old backup name");
    require(std::filesystem::exists(state / "chats/rename-destination.json.bak"), "rename transfers history backup");
    const auto& stale_source = renamed_source == "rename-a" ? rename_a : rename_b;
    try {
        save_chat_snapshot(renamed_source, stale_source.messages, stale_source.revision);
        require(false, "stale source recreated after rename");
    } catch (const ChatHistoryConflict&) {
    }
    const auto deleted_snapshot = load_chat_snapshot("rename-destination");
    require(delete_chat("rename-destination"), "delete renamed chat");
    require(!std::filesystem::exists(state / "chats/rename-destination.json.bak") &&
                !std::filesystem::exists(state / "chats/rename-destination.session.bak"),
            "delete removes recovery backups");
    require(load_chat("rename-destination").empty(), "deleted history cannot recover from its backup");
    try {
        save_chat_snapshot("rename-destination", deleted_snapshot.messages, deleted_snapshot.revision);
        require(false, "stale source recreated after delete");
    } catch (const ChatHistoryConflict&) {
    }
    require(std::filesystem::exists(state / "chats/.rename-destination.json.lock") &&
                std::filesystem::exists(state / "chats/rename-destination.session.lock"),
            "rename/delete retain stable lock sidecars");
    save_session_numeric_settings("settings-only", {{"token_budget_tokens", 300000}});
    require(!rename_chat(loser, "settings-only"), "rename does not overwrite destination settings without history");

    // Waiters get the lock in the order they asked for it.
    {
        const auto target = (root / "queue.json").string();
        std::vector<int> order;
        std::vector<std::thread> waiters;
        {
            nebula::persistence::FileLock held(target);
            for (int i = 0; i < 12; ++i) {
                waiters.emplace_back([&, i] {
                    nebula::persistence::FileLock turn(target);
                    order.push_back(i);
                    std::this_thread::sleep_for(5ms);
                });
                std::this_thread::sleep_for(20ms);
            }
            bool timed_out = false;
            try {
                nebula::persistence::FileLock late(target, 30ms);
            } catch (const std::system_error& error) {
                timed_out = error.code().value() == ETIMEDOUT;
            }
            require(timed_out, "a waiter behind others still times out");
            int asked = 0;
            nebula::persistence::FileLock left(target, 5s, [&] {
                return ++asked > 3;
            });
            require(!left.owns_lock(), "a waiter behind others can stop waiting");
        }
        for (auto& waiter : waiters)
            waiter.join();
        require(order.size() == 12 && std::is_sorted(order.begin(), order.end()), "the lock is given first come, first served");
    }

    std::filesystem::remove_all(root);
    std::cout << "PASS: cross-process config/session updates, layer isolation, timeout, crash release and symlink rejection\n";
}
