#include "tools/files.hpp"
#include "tools/registry.hpp"

#include <algorithm>
#include <fstream>
#include <string>

namespace {

bool valid_utf8(const std::string& text) {
    for (std::size_t i = 0; i < text.size();) {
        const unsigned char ch = static_cast<unsigned char>(text[i]);
        std::size_t length = 0;
        if (ch <= 0x7f)
            length = 1;
        else if (ch >= 0xc2 && ch <= 0xdf)
            length = 2;
        else if (ch >= 0xe0 && ch <= 0xef)
            length = 3;
        else if (ch >= 0xf0 && ch <= 0xf4)
            length = 4;
        else
            return false;
        if (i + length > text.size())
            return false;
        for (std::size_t j = 1; j < length; ++j)
            if ((static_cast<unsigned char>(text[i + j]) & 0xc0) != 0x80)
                return false;
        i += length;
    }
    return true;
}

std::size_t safe_utf8_prefix(const std::string& text, std::size_t limit) {
    std::size_t cursor = 0;
    std::size_t safe = 0;
    while (cursor < text.size() && cursor < limit) {
        const unsigned char ch = static_cast<unsigned char>(text[cursor]);
        std::size_t length = ch <= 0x7f ? 1 : (ch <= 0xdf ? 2 : (ch <= 0xef ? 3 : 4));
        if (cursor + length > limit || cursor + length > text.size())
            break;
        cursor += length;
        safe = cursor;
    }
    return safe;
}

} // namespace

nebula::Json handle_read_file(const nebula::Json& args) {
    const std::string path = args.value("path", "");
    if (path.empty())
        return {{"error", "path is required"}};

    const std::size_t line_start = std::max<std::size_t>(1, args.value("line_start", 1));
    const std::size_t line_count = std::clamp<std::size_t>(args.value("line_count", 2000), 1, 10000);
    const std::size_t max_bytes =
        std::clamp<std::size_t>(args.value("max_bytes", DEFAULT_FILE_OUTPUT_BYTES), 1, MAX_FILE_OUTPUT_BYTES);

    std::ifstream input(path, std::ios::binary);
    if (!input.is_open())
        return {{"error", "cannot open: " + path}};

    std::string content;
    content.reserve(std::min<std::size_t>(max_bytes, 8192));
    std::string line;
    std::size_t total_lines = 0;
    std::size_t returned_lines = 0;
    std::size_t line_end = 0;
    bool truncated = false;
    bool binary = false;

    while (std::getline(input, line)) {
        ++total_lines;
        if (line.find('\0') != std::string::npos)
            binary = true;
        if (total_lines < line_start)
            continue;
        if (returned_lines >= line_count) {
            truncated = true;
            continue;
        }

        std::string rendered = line;
        if (!input.eof())
            rendered.push_back('\n');
        if (!valid_utf8(rendered))
            return {{"error", "file is not valid UTF-8 text: " + path}};

        const std::size_t remaining = max_bytes - content.size();
        if (rendered.size() > remaining) {
            content.append(rendered, 0, safe_utf8_prefix(rendered, remaining));
            truncated = true;
            continue;
        }
        content += rendered;
        ++returned_lines;
        line_end = total_lines;
    }

    if (input.bad())
        return {{"error", "failed while reading: " + path}};
    if (binary)
        return {{"error", "refusing to return binary file: " + path}};
    if (line_start > total_lines + 1)
        return {{"error", "line_start is beyond end of file"}, {"total_lines", total_lines}};

    return {{"ok", true},
            {"path", path},
            {"content", content},
            {"line_start", line_start},
            {"line_end", line_end},
            {"total_lines", total_lines},
            {"truncated", truncated}};
}

nebula::Json handle_read_file(const nebula::Json& args, const ToolContext& context) {
    nebula::Json resolved = args;
    resolved["path"] = resolve_tool_path(context, args.value("path", ""));
    return handle_read_file(resolved);
}

void register_read_file_tool() {
    register_tool(
        {"read_file",
         "Read a bounded UTF-8 text-file range with line and truncation metadata.",
         {{"type", "object"},
          {"properties",
           {{"path", {{"type", "string"}}},
            {"line_start", {{"type", "integer"}, {"minimum", 1}, {"default", 1}}},
            {"line_count", {{"type", "integer"}, {"minimum", 1}, {"maximum", 10000}, {"default", 2000}}},
            {"max_bytes",
             {{"type", "integer"}, {"minimum", 1}, {"maximum", MAX_FILE_OUTPUT_BYTES}, {"default", DEFAULT_FILE_OUTPUT_BYTES}}}}},
          {"required", {"path"}}},
         [](const nebula::Json& args, const ToolContext& context) {
             return handle_read_file(args, context);
         }});
}
