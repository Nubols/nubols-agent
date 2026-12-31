#include "tools/changes.hpp"
#include "runtime/paths.hpp"

#include "platform/fs.hpp"
#include "platform/process.hpp"
#include "platform/subprocess.hpp"
#include "session/session.hpp"
#include "util/json_io.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <mutex>
#include <sstream>
#include <string>
#include <vector>

namespace fs = std::filesystem;

namespace {

std::atomic<unsigned long> g_change_sequence{0};
std::mutex g_change_mutex;

struct CommandResult {
    int code = -1;
    std::string output;
};

CommandResult git(const fs::path& repository, const std::vector<std::string>& arguments, bool trim = true) {
    CommandResult result;
    nebula::platform::SubprocessOptions opts;
    opts.argv.reserve(arguments.size() + 3);
    opts.argv.push_back("git");
    opts.argv.push_back("-C");
    opts.argv.push_back(repository.string());
    for (const auto& arg : arguments)
        opts.argv.push_back(arg);
    opts.stdin_null = true;
    opts.stdout_pipe = true;
    opts.merge_stderr_to_stdout = trim;
    opts.stderr_null = !trim;

    auto out = nebula::platform::run_command_capture(opts);
    if (out.spawn_failed) {
        result.output = "cannot start git";
        return result;
    }
    result.code = out.exit_code;
    result.output = std::move(out.stdout_data);
    if (trim) {
        while (!result.output.empty() && (result.output.back() == '\n' || result.output.back() == '\r'))
            result.output.pop_back();
    }
    return result;
}

std::string workspace_key(const std::string& root) {
    std::uint64_t hash = 1469598103934665603ULL;
    for (unsigned char ch : root) {
        hash ^= ch;
        hash *= 1099511628211ULL;
    }
    std::ostringstream out;
    out << std::hex << std::setw(16) << std::setfill('0') << hash;
    return out.str();
}

struct LedgerPaths {
    fs::path root;
    fs::path repository;
    fs::path journal;
    fs::path lock;
};

LedgerPaths paths_for(const std::string& workspace_root) {
    const fs::path base = nebula::runtime::state_root() / "workspaces" / workspace_key(workspace_root);
    return {base, base / "ledger", base / "changes.json", base / "lock"};
}

class LedgerLock {
public:
    explicit LedgerLock(const fs::path& path)
        : lock_(path.string(), std::chrono::seconds(30), [] {
            return false;
        }) {}
    bool ok() const {
        return lock_.owns_lock();
    }

private:
    nebula::platform::ExclusiveFileLock lock_;
};

bool write_text(const fs::path& path, const std::string& content, std::string& error) {
    std::error_code ec;
    if (!path.parent_path().empty())
        fs::create_directories(path.parent_path(), ec);
    if (ec) {
        error = "cannot create ledger directories: " + ec.message();
        return false;
    }
    std::ofstream output(path, std::ios::binary | std::ios::trunc);
    if (!output) {
        error = "cannot write ledger snapshot";
        return false;
    }
    output.write(content.data(), static_cast<std::streamsize>(content.size()));
    output.flush();
    if (!output) {
        error = "failed writing ledger snapshot";
        return false;
    }
    return true;
}

bool atomic_replace(const fs::path& path, const std::string& content, bool preserve_permissions, std::string& error) {
    static std::atomic<unsigned long> sequence{0};
    std::error_code ec;
    if (!path.parent_path().empty())
        fs::create_directories(path.parent_path(), ec);
    if (ec) {
        error = "cannot create parent directories: " + ec.message();
        return false;
    }
    const fs::path temporary =
        path.parent_path() / (path.filename().string() + ".nubols-restore-" + std::to_string(nebula::platform::process_id()) + "-" +
                              std::to_string(++sequence));
    if (!write_text(temporary, content, error))
        return false;
    if (preserve_permissions && fs::exists(path)) {
        const auto permissions = fs::status(path, ec).permissions();
        if (!ec)
            fs::permissions(temporary, permissions, ec);
        ec.clear();
    }
    fs::rename(temporary, path, ec);
    if (ec) {
        fs::remove(temporary, ec);
        error = "cannot atomically restore " + path.string();
        return false;
    }
    return true;
}

bool read_text(const fs::path& path, std::string& content, std::string& error) {
    std::ifstream input(path, std::ios::binary);
    if (!input) {
        error = "cannot read: " + path.string();
        return false;
    }
    std::ostringstream buffer;
    buffer << input.rdbuf();
    if (input.bad()) {
        error = "failed reading: " + path.string();
        return false;
    }
    content = buffer.str();
    return true;
}

bool initialize(const LedgerPaths& paths, const std::string& workspace_root, std::string& error) {
    std::error_code ec;
    fs::create_directories(paths.root, ec);
    if (ec) {
        error = "cannot create workspace ledger: " + ec.message();
        return false;
    }
    nebula::platform::restrict_dir_permissions(paths.root);
    const bool new_repository = !fs::exists(paths.repository / ".git");
    if (new_repository) {
        fs::create_directories(paths.repository, ec);
        if (ec || git(paths.repository, {"init", "-q"}).code != 0) {
            error = "cannot initialize shadow Git repository; install Git on PATH and check state-directory permissions";
            return false;
        }
    }
    if (git(paths.repository, {"config", "user.name", "Nubols Change Ledger"}).code != 0 ||
        git(paths.repository, {"config", "user.email", "nubols@localhost"}).code != 0 ||
        git(paths.repository, {"config", "commit.gpgsign", "false"}).code != 0 ||
        git(paths.repository, {"config", "core.autocrlf", "false"}).code != 0 ||
        git(paths.repository, {"config", "core.safecrlf", "false"}).code != 0 ||
        !write_text(paths.repository / ".git/info/attributes", "* -text -filter -ident\n", error) ||
        (new_repository && git(paths.repository, {"commit", "-q", "--allow-empty", "-m", "Initialize workspace ledger"}).code != 0)) {
        if (error.empty())
            error = "cannot configure shadow Git repository; check Git availability and state-directory permissions";
        return false;
    }
    const fs::path marker = paths.root / "workspace";
    if (!fs::exists(marker)) {
        if (!write_text(marker, workspace_root + "\n", error))
            return false;
    } else {
        std::string existing;
        if (!read_text(marker, existing, error))
            return false;
        while (!existing.empty() && (existing.back() == '\n' || existing.back() == '\r'))
            existing.pop_back();
        if (existing != workspace_root) {
            error = "workspace ledger hash collision";
            return false;
        }
    }
    return true;
}

bool resolve_workspace_path(const std::string& root_value, const std::string& path_value, fs::path& absolute, fs::path& relative,
                            std::string& error) {
    std::error_code ec;
    const fs::path root = fs::weakly_canonical(fs::path(root_value), ec);
    if (ec) {
        error = "cannot resolve workspace root";
        return false;
    }
    fs::path requested(path_value);
    if (!requested.is_absolute())
        requested = root / requested;
    fs::path parent = requested.has_parent_path() ? requested.parent_path() : root;
    parent = fs::weakly_canonical(parent, ec);
    if (ec) {
        error = "cannot resolve edited file parent";
        return false;
    }
    absolute = (parent / requested.filename()).lexically_normal();
    relative = fs::relative(absolute, root, ec);
    if (ec || relative.empty() || relative.is_absolute()) {
        error = "edited path is outside the workspace";
        return false;
    }
    for (const auto& part : relative) {
        if (part == "..") {
            error = "edited path is outside the workspace";
            return false;
        }
    }
    if (fs::is_symlink(fs::symlink_status(absolute, ec))) {
        error = "refusing to track edits through a symbolic link";
        return false;
    }
    return true;
}

bool stage_snapshot(const LedgerPaths& paths, const fs::path& relative, bool exists, const std::string& content,
                    const std::string& message, std::string& commit, std::string& blob, std::string& error) {
    const fs::path target = paths.repository / relative;
    std::error_code ec;
    if (exists) {
        if (!write_text(target, content, error))
            return false;
        CommandResult added = git(paths.repository, {"add", "-f", "--", relative.generic_string()});
        if (added.code != 0) {
            error = "cannot stage ledger snapshot: " + added.output;
            return false;
        }
    } else {
        fs::remove(target, ec);
        CommandResult removed = git(paths.repository, {"rm", "-q", "--ignore-unmatch", "--", relative.generic_string()});
        if (removed.code != 0) {
            error = "cannot stage removed ledger file: " + removed.output;
            return false;
        }
    }
    CommandResult committed = git(paths.repository, {"commit", "-q", "--allow-empty", "-m", message});
    if (committed.code != 0) {
        error = "cannot commit ledger snapshot: " + committed.output;
        return false;
    }
    CommandResult head = git(paths.repository, {"rev-parse", "HEAD"});
    if (head.code != 0) {
        error = "cannot resolve ledger commit";
        return false;
    }
    commit = head.output;
    blob.clear();
    if (exists) {
        CommandResult oid = git(paths.repository, {"rev-parse", "HEAD:" + relative.generic_string()});
        if (oid.code != 0) {
            error = "cannot resolve ledger blob";
            return false;
        }
        blob = oid.output;
    }
    return true;
}

std::string next_change_id() {
    const auto micros =
        std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::system_clock::now().time_since_epoch()).count();
    return "chg_" + std::to_string(micros) + "_" + std::to_string(++g_change_sequence);
}

json load_journal(const LedgerPaths& paths) {
    return nebula::json_io::load_array(paths.journal.string());
}

bool save_journal(const LedgerPaths& paths, const json& journal) {
    return nebula::json_io::atomic_write_json(paths.journal.string(), journal, 2, 0600);
}

std::string patch_between(const LedgerPaths& paths, const std::string& before_commit, const std::string& after_commit,
                          const fs::path& relative) {
    CommandResult diff = git(paths.repository, {"diff", "--no-color", "--no-ext-diff", "--unified=3", before_commit, after_commit,
                                                "--", relative.generic_string()});
    return diff.code == 0 ? diff.output : "";
}

bool blob_content(const LedgerPaths& paths, const std::string& blob, bool exists, std::string& content, std::string& error) {
    if (!exists) {
        content.clear();
        return true;
    }
    CommandResult result = git(paths.repository, {"cat-file", "blob", blob}, /*trim=*/false);
    if (result.code != 0) {
        error = "cannot read ledger blob";
        return false;
    }
    content = std::move(result.output);
    return true;
}

json error_json(const std::string& value) {
    return {{"error", value}};
}

} // namespace

json record_workspace_edit(const std::string& path, bool before_exists, const std::string& before_content,
                           const std::string& after_content, const ToolContext& context) {
    if (context.workspace_root.empty() || context.session_name.empty())
        return {{"tracked", false}};
    // Writable places outside the workspace (/tmp, /var/tmp) are edited but
    // not recorded: the ledger only reviews and reverts workspace files.
    {
        fs::path absolute, relative;
        std::string outside;
        if (!resolve_workspace_path(context.workspace_root, path, absolute, relative, outside) &&
            outside == "edited path is outside the workspace")
            return {{"tracked", false}};
    }

    std::lock_guard<std::mutex> process_lock(g_change_mutex);
    const LedgerPaths paths = paths_for(context.workspace_root);
    LedgerLock lock(paths.lock);
    if (!lock.ok())
        return error_json("cannot lock workspace change ledger");
    std::string error;
    if (!initialize(paths, context.workspace_root, error))
        return error_json(error);

    fs::path absolute, relative;
    if (!resolve_workspace_path(context.workspace_root, path, absolute, relative, error))
        return error_json(error);

    std::string before_commit, before_blob;
    if (!stage_snapshot(paths, relative, before_exists, before_content, "Synchronize " + relative.generic_string(), before_commit,
                        before_blob, error))
        return error_json(error);

    const std::string id = next_change_id();
    std::string after_commit, after_blob;
    if (!stage_snapshot(paths, relative, true, after_content, "Edit " + relative.generic_string() + " [" + id + "]", after_commit,
                        after_blob, error))
        return error_json(error);

    json record = {{"id", id},
                   {"path", relative.generic_string()},
                   {"absolute_path", absolute.string()},
                   {"session", context.session_name},
                   {"run_id", context.run_id},
                   {"tool_call_id", context.tool_call_id},
                   {"operation", before_exists ? "modify" : "create"},
                   {"status", "applied"},
                   {"before_exists", before_exists},
                   {"after_exists", true},
                   {"before_commit", before_commit},
                   {"after_commit", after_commit},
                   {"before_blob", before_blob},
                   {"after_blob", after_blob},
                   {"patch", patch_between(paths, before_commit, after_commit, relative)}};
    json journal = load_journal(paths);
    journal.push_back(record);
    if (!save_journal(paths, journal))
        return error_json("cannot persist change journal");
    return record;
}

json list_workspace_changes(const std::string& workspace_root, const std::string& session_name) {
    // A desktop chat can edit several projects during its lifetime. Its
    // recorded edits remain in each project's private ledger after CWD changes.
    if (workspace_root.empty()) {
        json changes = json::array();
        std::error_code ec;
        const fs::path workspaces = nebula::runtime::state_root() / "workspaces";
        if (!fs::exists(workspaces, ec))
            return {{"ok", true}, {"changes", changes}};
        for (fs::directory_iterator it(workspaces, ec), end; !ec && it != end; it.increment(ec)) {
            std::string root, error;
            if (!read_text(it->path() / "workspace", root, error))
                continue;
            while (!root.empty() && (root.back() == '\n' || root.back() == '\r'))
                root.pop_back();
            if (root.empty() || paths_for(root).root != it->path())
                continue;
            json result = list_workspace_changes(root, session_name);
            if (result.contains("error"))
                return result;
            for (auto& change : result["changes"])
                changes.push_back(std::move(change));
        }
        if (ec)
            return error_json("cannot enumerate workspace change ledgers: " + ec.message());
        std::sort(changes.begin(), changes.end(), [](const json& left, const json& right) {
            return left.value("id", "") < right.value("id", "");
        });
        return {{"ok", true}, {"changes", changes}};
    }
    std::lock_guard<std::mutex> process_lock(g_change_mutex);
    const LedgerPaths paths = paths_for(workspace_root);
    LedgerLock lock(paths.lock);
    if (!lock.ok())
        return error_json("cannot lock workspace change ledger");
    if (!fs::exists(paths.journal))
        return {{"ok", true}, {"changes", json::array()}};
    json changes = json::array();
    for (const auto& record : load_journal(paths)) {
        if (!session_name.empty() && record.value("session", "") != session_name)
            continue;
        json summary = record;
        summary.erase("patch");
        changes.push_back(std::move(summary));
    }
    return {{"ok", true}, {"changes", changes}};
}

json show_workspace_change(const std::string& workspace_root, const std::string& change_id) {
    if (workspace_root.empty()) {
        std::error_code ec;
        const fs::path workspaces = nebula::runtime::state_root() / "workspaces";
        for (fs::directory_iterator it(workspaces, ec), end; !ec && it != end; it.increment(ec)) {
            std::string root, error;
            if (!read_text(it->path() / "workspace", root, error))
                continue;
            while (!root.empty() && (root.back() == '\n' || root.back() == '\r'))
                root.pop_back();
            if (root.empty() || paths_for(root).root != it->path())
                continue;
            json result = show_workspace_change(root, change_id);
            if (!result.contains("error")) {
                result["workspace_root"] = root;
                return result;
            }
        }
        return error_json("change not found: " + change_id);
    }
    std::lock_guard<std::mutex> process_lock(g_change_mutex);
    const LedgerPaths paths = paths_for(workspace_root);
    LedgerLock lock(paths.lock);
    if (!lock.ok())
        return error_json("cannot lock workspace change ledger");
    for (const auto& record : load_journal(paths))
        if (record.value("id", "") == change_id)
            return {{"ok", true}, {"change", record}};
    return error_json("change not found: " + change_id);
}

json combined_workspace_patch(const std::string& workspace_root, const std::string& from_id, const std::string& to_id) {
    if (workspace_root.empty()) {
        const json found = show_workspace_change("", from_id);
        if (found.contains("error"))
            return found;
        return combined_workspace_patch(found.value("workspace_root", ""), from_id, to_id);
    }
    std::lock_guard<std::mutex> process_lock(g_change_mutex);
    const LedgerPaths paths = paths_for(workspace_root);
    LedgerLock lock(paths.lock);
    if (!lock.ok())
        return error_json("cannot lock workspace change ledger");
    json from, to;
    for (const auto& record : load_journal(paths)) {
        if (record.value("id", "") == from_id)
            from = record;
        if (record.value("id", "") == to_id)
            to = record;
    }
    if (from.is_null() || to.is_null())
        return error_json("change not found: " + (from.is_null() ? from_id : to_id));
    const std::string path = from.value("path", "");
    if (path.empty() || path != to.value("path", ""))
        return error_json("changes belong to different files");
    return {{"ok", true},
            {"path", path},
            {"patch", patch_between(paths, from.value("before_commit", ""), to.value("after_commit", ""), fs::path(path))}};
}

json mutate_workspace_change(const std::string& workspace_root, const std::string& change_id, const std::string& action) {
    if (workspace_root.empty()) {
        const json shown = show_workspace_change("", change_id);
        if (shown.contains("error"))
            return shown;
        return mutate_workspace_change(shown.at("workspace_root").get<std::string>(), change_id, action);
    }
    if (action != "revert" && action != "unrevert")
        return error_json("action must be revert or unrevert");
    std::lock_guard<std::mutex> process_lock(g_change_mutex);
    const LedgerPaths paths = paths_for(workspace_root);
    LedgerLock lock(paths.lock);
    if (!lock.ok())
        return error_json("cannot lock workspace change ledger");
    std::string error;
    if (!initialize(paths, workspace_root, error))
        return error_json(error);
    json journal = load_journal(paths);
    std::size_t index = journal.size();
    for (std::size_t i = 0; i < journal.size(); ++i)
        if (journal[i].value("id", "") == change_id) {
            index = i;
            break;
        }
    if (index == journal.size())
        return error_json("change not found: " + change_id);

    json& record = journal[index];
    const std::string expected_status = action == "revert" ? "applied" : "reverted";
    if (record.value("status", "") != expected_status)
        return error_json("change is already " + record.value("status", "unknown"));
    const std::string path = record.value("path", "");
    for (std::size_t i = index + 1; i < journal.size(); ++i) {
        if (journal[i].value("path", "") == path && journal[i].value("status", "") == "applied")
            return error_json("a newer applied change exists for " + path);
    }

    const fs::path absolute = record.value("absolute_path", "");
    const bool current_exists = fs::exists(absolute);
    std::string current;
    if (current_exists && !read_text(absolute, current, error))
        return error_json(error);
    std::string expected;
    const bool expected_exists = action == "revert" ? record.value("after_exists", true) : record.value("before_exists", false);
    const std::string expected_blob = action == "revert" ? record.value("after_blob", "") : record.value("before_blob", "");
    if (!blob_content(paths, expected_blob, expected_exists, expected, error))
        return error_json(error);
    if (current_exists != expected_exists || current != expected)
        return error_json("file changed outside Nubols; refusing to overwrite " + path);

    const bool target_exists = action == "revert" ? record.value("before_exists", false) : record.value("after_exists", true);
    const std::string target_blob = action == "revert" ? record.value("before_blob", "") : record.value("after_blob", "");
    std::string target;
    if (!blob_content(paths, target_blob, target_exists, target, error))
        return error_json(error);

    std::error_code ec;
    if (target_exists) {
        if (!atomic_replace(absolute, target, current_exists, error))
            return error_json(error);
    } else {
        fs::remove(absolute, ec);
        if (ec)
            return error_json("cannot remove reverted file: " + ec.message());
    }

    std::string commit, blob;
    if (!stage_snapshot(paths, fs::path(path), target_exists, target, (action == "revert" ? "Revert " : "Unrevert ") + change_id,
                        commit, blob, error)) {
        // Best-effort restoration of the pre-operation workspace state.
        if (expected_exists) {
            std::string ignored;
            (void)atomic_replace(absolute, expected, target_exists, ignored);
        } else {
            fs::remove(absolute, ec);
        }
        return error_json(error);
    }
    record["status"] = action == "revert" ? "reverted" : "applied";
    record[action + "_commit"] = commit;
    if (!save_journal(paths, journal))
        return error_json("cannot persist change status");
    return {{"ok", true}, {"change", record}};
}

json passive_workspace_change_event(const std::string& change_id, const std::string& action, const json& change) {
    const std::string path = change.value("path", "");
    const std::string status = change.value("status", "");
    return {{"role", "event"},
            {"hook", "workspace"},
            {"trigger", action},
            {"source", "frontend"},
            {"passive", true},
            {"silent", true},
            {"change_id", change_id},
            {"path", path},
            {"status", status},
            {"content", "The user " + action + "ed workspace change " + change_id + " for " + path + ". The change is now " + status +
                            ". Re-read the file before relying on earlier file contents."}};
}

void sync_workspace_change_event(json& messages, const std::string& change_id, const std::string& action, const json& change) {
    json kept = json::array();
    for (const auto& message : messages) {
        if (message.is_object() && message.value("role", "") == "event" && message.value("hook", "") == "workspace" &&
            message.value("passive", false) && message.value("change_id", "") == change_id)
            continue;
        kept.push_back(message);
    }
    if (action == "revert")
        kept.push_back(passive_workspace_change_event(change_id, action, change));
    messages = std::move(kept);
}

void register_workspace_changes_tool() {
    register_tool({"workspace_changes",
                   "Inspect, revert, or unrevert file changes recorded by EditFile in the current workspace. Revert and unrevert "
                   "refuse to overwrite externally modified files.",
                   {{"type", "object"},
                    {"properties",
                     {{"action", {{"type", "string"}, {"enum", {"list", "show", "revert", "unrevert"}}}},
                      {"change_id", {{"type", "string"}, {"description", "Required for show, revert, and unrevert."}}},
                      {"scope", {{"type", "string"}, {"enum", {"session", "workspace"}}, {"default", "session"}}}}},
                    {"required", {"action"}}},
                   [](const json& args, const ToolContext& context) -> json {
                       const std::string action = args.value("action", "");
                       const std::string root = context.workspace_root;
                       if (root.empty())
                           return {{"error", "workspace root is unavailable"}};
                       if (action == "list") {
                           const std::string session = args.value("scope", "session") == "workspace" ? "" : context.session_name;
                           return list_workspace_changes(root, session);
                       }
                       const std::string id = args.value("change_id", "");
                       if (id.empty())
                           return {{"error", "change_id is required"}};
                       if (action == "show")
                           return show_workspace_change(root, id);
                       return mutate_workspace_change(root, id, action);
                   }});
}
