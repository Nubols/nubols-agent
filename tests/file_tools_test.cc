#include "tools/files.hpp"
#include "tools/registry.hpp"

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>
#include <unistd.h>

namespace fs = std::filesystem;
using json = nlohmann::json;

namespace {

void require(bool condition, const std::string& message) {
    if (condition)
        return;
    std::cerr << "FAIL: " << message << "\n";
    std::exit(1);
}

class TempDir {
public:
    TempDir() {
        const char* home = std::getenv("HOME");
        require(home != nullptr && *home != '\0', "HOME is available");
        std::string pattern = std::string(home) + "/.nubols-file-tools-test-XXXXXX";
        char* created = mkdtemp(pattern.data());
        require(created != nullptr, "create temporary directory");
        path = created;
    }
    ~TempDir() {
        std::error_code ec;
        fs::remove_all(path, ec);
    }
    fs::path path;
};

} // namespace

int main() {
    TempDir temp;
    const fs::path source = temp.path / "source.txt";

    json created = handle_edit_file({{"path", source.string()}, {"old_text", ""}, {"new_text", "alpha\nbeta\ngamma\n"}});
    require(created.value("action", "") == "created", "edit_file creates new files");
    require(created.value("ok", false), "empty optional old_text is treated as omitted for file creation");

    json ambiguous_create = handle_edit_file({{"path", source.string()}, {"new_text", "overwrite"}});
    require(ambiguous_create.contains("error"), "edit_file refuses blind overwrite of existing files");

    json updated = handle_edit_file({{"path", source.string()}, {"old_text", "beta"}, {"new_text", "BETA"}});
    require(updated.value("replacements", 0) == 1, "edit_file replaces unique exact text");

    json stale = handle_edit_file({{"path", source.string()}, {"old_text", "missing"}, {"new_text", "value"}});
    require(stale.contains("error"), "edit_file rejects stale old_text");
    for (const auto& entry : fs::directory_iterator(temp.path))
        require(entry.path() == source, "edit_file leaves no lock sidecars beside edited files");

    // A missing file is reported as missing, even when its folder is missing too.
    const fs::path nowhere = temp.path / "no-such-dir" / "file.txt";
    json missing_file = handle_edit_file({{"path", (temp.path / "absent.txt").string()}, {"old_text", "x"}, {"new_text", "y"}});
    require(missing_file.value("error", "").rfind("file does not exist: ", 0) == 0,
            "edit_file reports a missing file: " + missing_file.dump());
    json missing_both = handle_edit_file({{"path", nowhere.string()}, {"old_text", "x"}, {"new_text", "y"}});
    require(missing_both.value("error", "").rfind("file does not exist: ", 0) == 0,
            "a replacement in a missing folder reports the file, not the folder: " + missing_both.dump());
    json new_in_missing = handle_edit_file({{"path", nowhere.string()}, {"new_text", "y"}});
    require(new_in_missing.value("error", "").rfind("parent directory does not exist: ", 0) == 0,
            "creating a file in a missing folder reports the folder: " + new_in_missing.dump());
    require(!fs::exists(nowhere.parent_path()), "a failed edit creates no folder");

    json read = handle_read_file({{"path", source.string()}, {"line_start", 2}, {"line_count", 1}});
    require(read.value("content", "") == "BETA\n", "read_file returns requested line range");
    require(read.value("total_lines", 0) == 3, "read_file reports total lines");
    require(read.value("truncated", false), "read_file reports omitted lines");

    json byte_limited = handle_read_file({{"path", source.string()}, {"max_bytes", 4}});
    require(byte_limited.value("truncated", false), "read_file caps returned bytes");
    require(byte_limited.value("content", "").size() <= 4, "read_file honors byte cap");

    fs::create_directories(temp.path / "nested");
    {
        std::ofstream other(temp.path / "nested" / "other.cc");
        other << "one\nneedle here\nthree\n";
    }
    json search =
        handle_search_files({{"path", temp.path.string()}, {"pattern", "needle"}, {"fixed_strings", true}, {"glob", "*.cc"}});
    require(search["matches"].size() == 1, "search_files filters and finds text");
    require(search["matches"][0].value("line", 0) == 2, "search_files reports line number");

    json listed = handle_list_files({{"path", temp.path.string()}, {"recursive", true}, {"glob", "*.cc"}});
    require(listed["entries"].size() == 1, "list_files applies recursive glob");

    const fs::path workspace = temp.path / "workspace";
    const fs::path outside = temp.path / "outside.txt";
    fs::create_directories(workspace);
    ToolContext sandbox;
    sandbox.workspace_root = workspace.string();
    sandbox.security_mode = SecurityMode::Sandbox;

    json sandbox_inside = handle_edit_file({{"path", (workspace / "inside.txt").string()}, {"new_text", "inside"}}, sandbox);
    require(sandbox_inside.value("ok", false), "sandbox permits workspace edits");
    json sandbox_outside = handle_edit_file({{"path", outside.string()}, {"new_text", "outside"}}, sandbox);
    require(sandbox_outside.contains("error") && !fs::exists(outside), "sandbox blocks edits outside the workspace");

    const fs::path external_dir = temp.path / "external";
    fs::create_directories(external_dir);
    fs::create_directory_symlink(external_dir, workspace / "escape");
    json symlink_escape =
        handle_edit_file({{"path", (workspace / "escape" / "escaped.txt").string()}, {"new_text", "escaped"}}, sandbox);
    require(symlink_escape.contains("error") && !fs::exists(external_dir / "escaped.txt"), "sandbox blocks symlink write escapes");

    ToolContext default_mode;
    default_mode.workspace_root = workspace.string();
    json default_outside = handle_edit_file({{"path", outside.string()}, {"new_text", "allowed"}}, default_mode);
    require(default_outside.value("ok", false) && fs::exists(outside), "default mode permits approved edits outside the workspace");
    // A chat records workspace edits for review; a scratch file in /tmp is
    // written but not recorded, instead of failing the edit.
    ToolContext tracked = default_mode;
    tracked.session_name = "scratch-edit";
    const fs::path scratch = fs::path("/tmp") / ("nubols-file-tools-" + std::to_string(getpid()) + ".sh");
    json scratch_edit = handle_edit_file({{"path", scratch.string()}, {"new_text", "echo hi\n"}}, tracked);
    require(scratch_edit.value("ok", false) && fs::exists(scratch) && !scratch_edit.contains("error"),
            "edits in /tmp succeed without change tracking: " + scratch_edit.dump());
    fs::remove(scratch);

    const fs::path project = workspace / "project";
    fs::create_directories(project);
    ToolContext project_context;
    project_context.workspace_root = workspace.string();
    project_context.working_directory = project.string();
    project_context.security_mode = SecurityMode::Sandbox;
    json project_edit = handle_edit_file({{"path", "relative.txt"}, {"new_text", "project needle\n"}}, project_context);
    require(project_edit.value("ok", false) && fs::exists(project / "relative.txt"),
            "edit_file resolves relative paths from the session CWD");
    json project_read = handle_read_file({{"path", "relative.txt"}}, project_context);
    require(project_read.value("content", "") == "project needle\n", "read_file resolves relative paths from the session CWD");
    json project_list = handle_list_files({{"path", "."}}, project_context);
    require(project_list["entries"].size() == 1, "list_files resolves its root from the session CWD");
    json project_search = handle_search_files({{"path", "."}, {"pattern", "needle"}, {"fixed_strings", true}}, project_context);
    require(project_search["matches"].size() == 1, "search_files resolves its root from the session CWD");

    std::cout << "PASS: bounded read, atomic edit, search, and list file tools\n";
    return 0;
}
