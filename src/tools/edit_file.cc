#include "runtime/configuration/configuration_documents.hpp"
#include "runtime/paths.hpp"
#include "security/security_mode.hpp"
#include "tools/changes.hpp"
#include "tools/files.hpp"
#include "tools/registry.hpp"
#include "util/file_lock.hpp"
#include <memory>

#include <atomic>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <system_error>
#include <unistd.h>

namespace fs = std::filesystem;

namespace {

std::atomic<unsigned long> temp_counter{0};

bool read_existing(const fs::path& path, std::string& content, std::string& error) {
    std::error_code ec;
    const auto size = fs::file_size(path, ec);
    if (ec) {
        error = "cannot stat: " + path.string();
        return false;
    }
    if (size > MAX_EDIT_FILE_BYTES) {
        error = "file exceeds edit limit of " + std::to_string(MAX_EDIT_FILE_BYTES) + " bytes";
        return false;
    }
    std::ifstream input(path, std::ios::binary);
    if (!input) {
        error = "cannot open: " + path.string();
        return false;
    }
    std::ostringstream buffer;
    buffer << input.rdbuf();
    if (input.bad()) {
        error = "failed while reading: " + path.string();
        return false;
    }
    content = buffer.str();
    if (content.find('\0') != std::string::npos) {
        error = "refusing to edit binary file: " + path.string();
        return false;
    }
    return true;
}

bool atomic_write(const fs::path& path, const std::string& content, bool preserve_permissions, std::string& error) {
    const fs::path parent = path.has_parent_path() ? path.parent_path() : fs::path(".");
    const fs::path temporary = parent / (path.filename().string() + ".nubols-tmp-" + std::to_string(getpid()) + "-" +
                                         std::to_string(temp_counter.fetch_add(1)));

    {
        std::ofstream output(temporary, std::ios::binary | std::ios::trunc);
        if (!output) {
            error = "cannot create temporary file beside: " + path.string();
            return false;
        }
        output.write(content.data(), static_cast<std::streamsize>(content.size()));
        output.flush();
        if (!output) {
            error = "failed while writing temporary file for: " + path.string();
            output.close();
            std::error_code ignored;
            fs::remove(temporary, ignored);
            return false;
        }
    }

    std::error_code ec;
    if (preserve_permissions) {
        const auto permissions = fs::status(path, ec).permissions();
        if (!ec)
            fs::permissions(temporary, permissions, ec);
        ec.clear();
    }
    fs::rename(temporary, path, ec);
    if (ec) {
        std::error_code ignored;
        fs::remove(temporary, ignored);
        error = "cannot replace " + path.string() + ": " + ec.message();
        return false;
    }
    return true;
}

} // namespace

// Edit locks live in Nubols state, not beside the edited file: the sidecar
// inode must outlive every edit, so one per file would litter repositories.
// A hash collision only serializes two unrelated edits.
static std::string edit_lock_target(const fs::path& path) {
    std::error_code error;
    auto identity = fs::weakly_canonical(fs::absolute(path), error);
    if (error)
        identity = fs::absolute(path).lexically_normal();
    std::ostringstream name;
    name << std::hex << std::hash<std::string>{}(identity.string());
    return (nebula::runtime::nebula_root() / "locks" / "edits" / name.str()).string();
}

static nlohmann::json handle_edit_file_impl(const nlohmann::json& args, const ToolContext& context) {
    const std::string raw_path = args.value("path", "");
    if (raw_path.empty())
        return {{"error", "path is required"}};
    if (!args.contains("new_text") || !args["new_text"].is_string())
        return {{"error", "new_text is required and must be a string"}};

    const fs::path path(resolve_tool_path(context, raw_path));
    std::string boundary_error;
    const bool inside_workspace =
        !context.workspace_root.empty() && sandbox_write_path_allowed(context.workspace_root, path, &boundary_error);
    if (context.security_mode == SecurityMode::Sandbox && context.workspace_root.empty())
        return {{"error", "sandbox workspace is unavailable"}};
    if (context.security_mode == SecurityMode::Sandbox && !inside_workspace)
        return {{"error", boundary_error}};
    const bool track_change = inside_workspace && !context.workspace_root.empty() && !context.session_name.empty();
    ToolContext ledger_context = context;
    if (!context.change_ledger_root.empty())
        ledger_context.workspace_root = context.change_ledger_root;
    const std::string new_text = args["new_text"].get<std::string>();
    // Configuration replacements delegate to the shared service, which checks
    // the exact snapshot under its lock. Other edits hold a lock across the
    // whole read/match/replace operation so disjoint edits preserve each other.
    const bool configuration_file = nebula::runtime::is_configuration_file(path.string());
    if (args.contains("old_text") && !args["old_text"].is_string())
        return {{"error", "old_text must be a string when provided"}};
    const bool replacing =
        args.contains("old_text") && args["old_text"].is_string() && !args["old_text"].get_ref<const std::string&>().empty();
    const bool parent_missing = path.has_parent_path() && !fs::exists(path.parent_path());
    // Replacing text needs the file itself: say that, not that its folder is
    // missing too (the path is usually wrong, not the folder).
    if (replacing && parent_missing)
        return {{"error", "file does not exist: " + raw_path}};
    std::unique_ptr<nebula::persistence::FileLock> transaction;
    if (!configuration_file) {
        if (parent_missing && !args.value("create_parent_dirs", false))
            return {{"error", "parent directory does not exist: " + path.parent_path().string() +
                                  " (pass create_parent_dirs to create it)"}};
        // Configuration files use the service's shared lock identity.
        transaction = std::make_unique<nebula::persistence::FileLock>(edit_lock_target(path));
    }
    const bool exists = fs::exists(path);
    if (context.security_mode == SecurityMode::Sandbox && exists) {
        std::error_code link_error;
        const auto links = fs::hard_link_count(path, link_error);
        if (!link_error && links > 1)
            return {{"error", "sandbox refuses to edit files with hard links"}};
    }
    const bool has_old_text = replacing;

    if (!exists) {
        if (has_old_text)
            return {{"error", "file does not exist: " + raw_path}};
        if (new_text.size() > MAX_EDIT_FILE_BYTES)
            return {{"error", "new file exceeds edit limit"}};
        if (path.has_parent_path() && !fs::exists(path.parent_path())) {
            if (!args.value("create_parent_dirs", false))
                return {{"error", "parent directory does not exist: " + path.parent_path().string() +
                                      " (pass create_parent_dirs to create it)"}};
            std::error_code ec;
            fs::create_directories(path.parent_path(), ec);
            if (ec)
                return {{"error", "cannot create parent directories: " + ec.message()}};
        }
        std::string error;
        if (configuration_file)
            nebula::runtime::commit_configuration_file(path.string(), std::nullopt, new_text, context.working_directory);
        else if (!atomic_write(path, new_text, false, error))
            return {{"error", error}};
        json change;
        if (track_change) {
            change = record_workspace_edit(path.string(), false, "", new_text, ledger_context);
            if (change.contains("error")) {
                std::error_code rollback_error;
                if (configuration_file) {
                    // A concurrent editor may already have changed the file.
                    nebula::persistence::FileLock rollback_lock(path.string());
                    std::string current, read_error;
                    if (read_existing(path, current, read_error) && current == new_text)
                        fs::remove(path, rollback_error);
                    else
                        rollback_error = std::make_error_code(std::errc::state_not_recoverable);
                } else
                    fs::remove(path, rollback_error);
                return {{"error", "change tracking failed: " + change.value("error", "unknown") +
                                      (rollback_error ? "; rollback failed: " + rollback_error.message() : "")}};
            }
        }
        json result = {
            {"ok", true}, {"path", raw_path}, {"action", "created"}, {"replacements", 0}, {"bytes_written", new_text.size()}};
        if (track_change && change.value("tracked", true))
            result["change"] = std::move(change);
        return result;
    }

    if (!fs::is_regular_file(path))
        return {{"error", "path is not a regular file"}};
    if (!has_old_text)
        return {{"error", "old_text is required when editing an existing file"}};
    const std::string old_text = args["old_text"].get<std::string>();

    std::string content;
    std::string error;
    if (!read_existing(path, content, error))
        return {{"error", error}};

    std::size_t occurrences = 0;
    for (std::size_t pos = 0; (pos = content.find(old_text, pos)) != std::string::npos; pos += old_text.size())
        ++occurrences;
    if (occurrences == 0)
        return {{"error", "old_text was not found; file may have changed"}};

    const bool replace_all = args.value("replace_all", false);
    if (occurrences > 1 && !replace_all)
        return {{"error", "old_text is not unique"}, {"occurrences", occurrences}};

    const std::string before_content = content;
    std::size_t replacements = 0;
    std::size_t pos = 0;
    do {
        pos = content.find(old_text, pos);
        if (pos == std::string::npos)
            break;
        content.replace(pos, old_text.size(), new_text);
        pos += new_text.size();
        ++replacements;
    } while (replace_all);

    if (content.size() > MAX_EDIT_FILE_BYTES)
        return {{"error", "edited file would exceed edit limit"}};
    if (configuration_file)
        nebula::runtime::commit_configuration_file(path.string(), before_content, content, context.working_directory);
    else if (!atomic_write(path, content, true, error))
        return {{"error", error}};
    json change;
    if (track_change) {
        change = record_workspace_edit(path.string(), true, before_content, content, ledger_context);
        if (change.contains("error")) {
            std::string rollback_error;
            bool rolled_back = false;
            if (configuration_file) {
                try {
                    rolled_back =
                        nebula::runtime::commit_configuration_file(path.string(), content, before_content, context.working_directory);
                } catch (const std::exception& failure) {
                    rollback_error = failure.what();
                }
            } else
                rolled_back = atomic_write(path, before_content, true, rollback_error);
            return {{"error", "change tracking failed: " + change.value("error", "unknown") +
                                  (rolled_back ? "" : "; rollback failed: " + rollback_error)}};
        }
    }
    json result = {
        {"ok", true}, {"path", raw_path}, {"action", "updated"}, {"replacements", replacements}, {"bytes_written", content.size()}};
    if (track_change && change.value("tracked", true))
        result["change"] = std::move(change);
    return result;
}

nlohmann::json handle_edit_file(const nlohmann::json& args) {
    return handle_edit_file(args, ToolContext{});
}

nlohmann::json handle_edit_file(const nlohmann::json& args, const ToolContext& context) {
    try {
        return handle_edit_file_impl(args, context);
    } catch (const nebula::runtime::DocumentError& error) {
        return {{"error", error.what()}, {"conflict", error.failure == nebula::runtime::DocumentFailure::Conflict}};
    } catch (const std::system_error& error) {
        return {{"error", std::string("File persistence failed: ") + error.what()}};
    }
}

void register_edit_file_tool() {
    register_tool({"edit_file",
                   "Create a new text file or atomically replace the smallest unique exact text span in an existing file. For a local "
                   "change, pass only that local old_text and new_text so unrelated bytes are preserved. Existing files require "
                   "old_text, preventing blind overwrites.",
                   {{"type", "object"},
                    {"properties",
                     {{"path", {{"type", "string"}}},
                      {"old_text", {{"type", "string"}, {"description", "Exact existing text. Omit only when creating a new file."}}},
                      {"new_text", {{"type", "string"}}},
                      {"replace_all", {{"type", "boolean"}, {"default", false}}},
                      {"create_parent_dirs", {{"type", "boolean"}, {"default", false}}}}},
                    {"required", {"path", "new_text"}}},
                   [](const json& args, const ToolContext& context) {
                       return handle_edit_file(args, context);
                   }});
}
