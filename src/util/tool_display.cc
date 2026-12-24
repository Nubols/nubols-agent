#include "util/tool_display.hpp"

#include <cctype>

namespace {

std::string compact(std::string value, std::size_t limit = 96) {
    const std::size_t newline = value.find_first_of("\r\n");
    if (newline != std::string::npos)
        value.resize(newline);
    for (char& ch : value)
        if (ch == '\t')
            ch = ' ';
    if (value.size() > limit) {
        std::size_t end = limit > 3 ? limit - 3 : 0;
        // Not in the middle of a UTF-8 character.
        while (end > 0 && (static_cast<unsigned char>(value[end]) & 0xC0) == 0x80)
            --end;
        value.resize(end);
        value += "...";
    }
    return value;
}

std::string value_for(const json& args, const char* key) {
    if (!args.is_object() || !args.contains(key))
        return "";
    const json& value = args[key];
    return compact(value.is_string() ? value.get<std::string>() : value.dump());
}

std::string list_files_target(const json& args) {
    const std::string path = args.value("path", ".");
    const std::string glob = args.value("glob", "");
    if (glob.empty() || glob == "*")
        return compact(path);
    if (path.empty() || path == ".")
        return compact(glob);
    const bool has_separator = path.back() == '/' || path.back() == '\\';
    return compact(path + (has_separator ? "" : "/") + glob);
}

} // namespace

std::string tool_display_label(const std::string& name) {
    if (name == "load_mcp")
        return "LoadMCP";
    std::string out;
    bool capitalize = true;
    for (unsigned char ch : name) {
        if (ch == '_' || ch == '-' || ch == ' ') {
            capitalize = true;
            continue;
        }
        out += capitalize ? static_cast<char>(std::toupper(ch)) : static_cast<char>(ch);
        capitalize = false;
    }
    return out.empty() ? "Tool" : out;
}

std::string tool_primary_argument(const std::string& name, const json& args) {
    if (!args.is_object())
        return "";
    if (name == "inspect_configuration" && args.contains("documentation"))
        return "documentation=" + compact(args["documentation"].dump());
    if (name == "configure")
        return value_for(args, "changes");
    if (name == "set_agent") {
        const auto agent = value_for(args, "agent");
        return agent.empty() ? value_for(args, "agent_md") : agent;
    }
    if (name == "list_files")
        return list_files_target(args);
    if (name == "workspace_changes") {
        const std::string action = value_for(args, "action");
        const std::string id = value_for(args, "change_id");
        return action + (id.empty() ? "" : ":" + id);
    }
    if (name == "bash") {
        const std::string cmd = value_for(args, "cmd");
        return cmd.empty() ? value_for(args, "command") : cmd;
    }
    if (name == "read_file" || name == "edit_file")
        return value_for(args, "path");
    if (name == "load_skill" || name == "load_mcp")
        return value_for(args, "name");

    static constexpr const char* candidates[] = {"path", "query", "url", "name", "cmd", "pattern"};
    for (const char* candidate : candidates) {
        const std::string value = value_for(args, candidate);
        if (!value.empty())
            return value;
    }
    return "";
}

json tool_display_metadata(const std::string& name, const json& args) {
    std::string kind = "json";
    if (name == "bash")
        kind = "command";
    else if (name == "edit_file")
        kind = "edit";
    else if (name == "list_files")
        kind = "list";
    else if (name == "read_file" || name == "load_skill" || name == "load_mcp")
        kind = "silent";
    return {{"label", tool_display_label(name)}, {"primary", tool_primary_argument(name, args)}, {"kind", kind}};
}
