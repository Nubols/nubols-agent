#include "tools/files.hpp"
#include "tools/registry.hpp"

#include "util/glob.hpp"
#include <algorithm>
#include <filesystem>
#include <string>
#include <vector>

namespace fs = std::filesystem;

namespace {

bool hidden_relative_path(const fs::path& relative) {
    for (const auto& part : relative) {
        const std::string name = part.string();
        if (name.size() > 1 && name[0] == '.')
            return true;
    }
    return false;
}

bool matches_glob(const fs::path& relative, const std::string& glob) {
    if (glob.empty())
        return true;
    return nebula::util::glob_match(glob, relative.generic_string(), true) ||
           nebula::util::glob_match(glob, relative.filename().string(), false);
}

nlohmann::json file_entry(const fs::path& path) {
    std::error_code ec;
    const fs::file_status status = fs::symlink_status(path, ec);
    std::string type = "other";
    if (!ec && fs::is_symlink(status))
        type = "symlink";
    else if (!ec && fs::is_directory(status))
        type = "directory";
    else if (!ec && fs::is_regular_file(status))
        type = "file";

    nlohmann::json entry = {{"path", path.generic_string()}, {"type", type}};
    if (type == "file") {
        const auto size = fs::file_size(path, ec);
        if (!ec)
            entry["size"] = size;
    }
    return entry;
}

} // namespace

nlohmann::json handle_list_files(const nlohmann::json& args) {
    const fs::path root(args.value("path", "."));
    if (!fs::exists(root))
        return {{"error", "path does not exist"}};
    const std::string glob = args.value("glob", "");
    const bool recursive = args.value("recursive", false);
    const bool include_hidden = args.value("include_hidden", false);
    const std::size_t max_results = std::clamp<std::size_t>(args.value("max_results", 500), 1, 5000);

    std::vector<nlohmann::json> collected;
    bool truncated = false;
    auto add = [&](const fs::path& path, const fs::path& relative) {
        if ((!include_hidden && hidden_relative_path(relative)) || !matches_glob(relative, glob))
            return;
        if (collected.size() >= max_results) {
            truncated = true;
            return;
        }
        collected.push_back(file_entry(path));
    };

    std::error_code ec;
    if (!fs::is_directory(root, ec)) {
        add(root, root.filename());
    } else if (recursive) {
        fs::recursive_directory_iterator it(root, fs::directory_options::skip_permission_denied, ec);
        const fs::recursive_directory_iterator end;
        while (!ec && it != end && !truncated) {
            const fs::path relative = fs::relative(it->path(), root, ec);
            if (ec)
                break;
            if (!include_hidden && hidden_relative_path(relative) && it->is_directory(ec))
                it.disable_recursion_pending();
            add(it->path(), relative);
            it.increment(ec);
        }
    } else {
        fs::directory_iterator it(root, fs::directory_options::skip_permission_denied, ec);
        const fs::directory_iterator end;
        while (!ec && it != end && !truncated) {
            add(it->path(), it->path().filename());
            it.increment(ec);
        }
    }
    if (ec)
        return {{"error", "failed while listing: " + ec.message()}};

    std::sort(collected.begin(), collected.end(), [](const auto& left, const auto& right) {
        return left.value("path", "") < right.value("path", "");
    });
    nlohmann::json entries = nlohmann::json::array();
    for (auto& entry : collected)
        entries.push_back(std::move(entry));
    return {{"ok", true}, {"path", root.generic_string()}, {"entries", entries}, {"truncated", truncated}};
}

nlohmann::json handle_list_files(const nlohmann::json& args, const ToolContext& context) {
    nlohmann::json resolved = args;
    resolved["path"] = resolve_tool_path(context, args.value("path", "."));
    return handle_list_files(resolved);
}

void register_list_files_tool() {
    register_tool({"list_files",
                   "List files and directories with optional recursion, glob filtering, and bounded results.",
                   {{"type", "object"},
                    {"properties",
                     {{"path", {{"type", "string"}, {"default", "."}}},
                      {"glob", {{"type", "string"}}},
                      {"recursive", {{"type", "boolean"}, {"default", false}}},
                      {"include_hidden", {{"type", "boolean"}, {"default", false}}},
                      {"max_results", {{"type", "integer"}, {"minimum", 1}, {"maximum", 5000}, {"default", 500}}}}}},
                   [](const nlohmann::json& args, const ToolContext& context) {
                       return handle_list_files(args, context);
                   }});
}
