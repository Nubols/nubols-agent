#include "tools/files.hpp"
#include "tools/registry.hpp"

#include "util/glob.hpp"
#include <algorithm>
#include <cctype>
#include <filesystem>
#include <fstream>
#include <regex>
#include <string>
#include <vector>

namespace fs = std::filesystem;

namespace {

std::vector<std::string> requested_globs(const nlohmann::json& args) {
    std::vector<std::string> globs;
    if (!args.contains("glob"))
        return globs;
    if (args["glob"].is_string())
        globs.push_back(args["glob"].get<std::string>());
    else if (args["glob"].is_array())
        for (const auto& item : args["glob"])
            if (item.is_string())
                globs.push_back(item.get<std::string>());
    return globs;
}

bool hidden_relative_path(const fs::path& relative) {
    for (const auto& part : relative) {
        const std::string name = part.string();
        if (name.size() > 1 && name[0] == '.')
            return true;
    }
    return false;
}

bool matches_globs(const fs::path& relative, const std::vector<std::string>& globs) {
    if (globs.empty())
        return true;
    const std::string path = relative.generic_string();
    const std::string name = relative.filename().string();
    return std::any_of(globs.begin(), globs.end(), [&](const std::string& glob) {
        return nebula::util::glob_match(glob, path, true) || nebula::util::glob_match(glob, name, false);
    });
}

std::string lowercase(std::string text) {
    std::transform(text.begin(), text.end(), text.begin(), [](unsigned char ch) {
        return static_cast<char>(std::tolower(ch));
    });
    return text;
}

std::string preview(std::string line) {
    constexpr std::size_t limit = 1000;
    if (line.size() > limit)
        line = line.substr(0, limit) + "...";
    for (char& ch : line)
        if (ch == '\0')
            ch = '?';
    return line;
}

} // namespace

nlohmann::json handle_search_files(const nlohmann::json& args) {
    const std::string pattern = args.value("pattern", "");
    if (pattern.empty())
        return {{"error", "pattern is required"}};
    const fs::path root(args.value("path", "."));
    if (!fs::exists(root))
        return {{"error", "search path does not exist"}};

    const bool case_sensitive = args.value("case_sensitive", true);
    const bool fixed_strings = args.value("fixed_strings", false);
    const bool include_hidden = args.value("include_hidden", false);
    const std::size_t max_results = std::clamp<std::size_t>(args.value("max_results", 100), 1, 1000);
    const auto globs = requested_globs(args);

    std::optional<std::regex> expression;
    if (!fixed_strings) {
        try {
            auto flags = std::regex_constants::ECMAScript;
            if (!case_sensitive)
                flags |= std::regex_constants::icase;
            expression.emplace(pattern, flags);
        } catch (const std::regex_error& error) {
            return {{"error", "invalid regular expression: " + std::string(error.what())}};
        }
    }
    const std::string comparable_pattern = case_sensitive ? pattern : lowercase(pattern);

    nlohmann::json matches = nlohmann::json::array();
    std::size_t files_searched = 0;
    bool truncated = false;

    auto search_file = [&](const fs::path& file, const fs::path& relative) {
        if (truncated || !matches_globs(relative, globs))
            return;
        std::error_code ec;
        if (!fs::is_regular_file(file, ec) || ec)
            return;
        const auto size = fs::file_size(file, ec);
        if (ec || size > MAX_EDIT_FILE_BYTES)
            return;

        std::ifstream input(file, std::ios::binary);
        if (!input)
            return;
        ++files_searched;
        std::string line;
        std::size_t line_number = 0;
        while (std::getline(input, line)) {
            ++line_number;
            if (line.find('\0') != std::string::npos)
                break;
            std::size_t column = std::string::npos;
            if (fixed_strings) {
                const std::string comparable = case_sensitive ? line : lowercase(line);
                column = comparable.find(comparable_pattern);
            } else {
                std::smatch match;
                if (std::regex_search(line, match, *expression))
                    column = static_cast<std::size_t>(match.position());
            }
            if (column == std::string::npos)
                continue;
            matches.push_back(
                {{"path", file.generic_string()}, {"line", line_number}, {"column", column + 1}, {"text", preview(line)}});
            if (matches.size() >= max_results) {
                truncated = true;
                break;
            }
        }
    };

    if (fs::is_regular_file(root)) {
        search_file(root, root.filename());
    } else if (fs::is_directory(root)) {
        std::error_code ec;
        fs::recursive_directory_iterator it(root, fs::directory_options::skip_permission_denied, ec);
        const fs::recursive_directory_iterator end;
        while (!ec && it != end && !truncated) {
            const fs::path relative = fs::relative(it->path(), root, ec);
            if (ec)
                break;
            if (!include_hidden && hidden_relative_path(relative)) {
                if (it->is_directory(ec))
                    it.disable_recursion_pending();
            } else {
                search_file(it->path(), relative);
            }
            it.increment(ec);
        }
    } else {
        return {{"error", "search path is not a regular file or directory"}};
    }

    return {{"ok", true},
            {"pattern", pattern},
            {"path", root.generic_string()},
            {"matches", matches},
            {"files_searched", files_searched},
            {"truncated", truncated}};
}

nlohmann::json handle_search_files(const nlohmann::json& args, const ToolContext& context) {
    nlohmann::json resolved = args;
    resolved["path"] = resolve_tool_path(context, args.value("path", "."));
    return handle_search_files(resolved);
}

void register_search_files_tool() {
    register_tool({"search_files",
                   "Search bounded text files recursively using a regular expression or fixed string.",
                   {{"type", "object"},
                    {"properties",
                     {{"pattern", {{"type", "string"}}},
                      {"path", {{"type", "string"}, {"default", "."}}},
                      {"glob", {{"description", "Filename/path glob or array of globs, such as *.cc or src/*.cc"}}},
                      {"case_sensitive", {{"type", "boolean"}, {"default", true}}},
                      {"fixed_strings", {{"type", "boolean"}, {"default", false}}},
                      {"include_hidden", {{"type", "boolean"}, {"default", false}}},
                      {"max_results", {{"type", "integer"}, {"minimum", 1}, {"maximum", 1000}, {"default", 100}}}}},
                    {"required", {"pattern"}}},
                   [](const nlohmann::json& args, const ToolContext& context) {
                       return handle_search_files(args, context);
                   }});
}
