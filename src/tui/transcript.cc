#include "tui/transcript.hpp"
#include "agent/provider_setup.hpp"
#include "linenoise.h"

#include "tui/colors.hpp"
#include "tui/markdown.hpp"
#include "util/attached_files.hpp"
#include "util/tool_display.hpp"

#include "platform/terminal.hpp"
#include <algorithm>
#include <atomic>
#include <cctype>
#include <cwchar>
#include <filesystem>
#include <iomanip>
#include <iostream>
#include <mutex>
#include <set>
#include <sstream>
#include <utility>

namespace tui {

std::string compact_preview(std::string text, std::size_t max_len) {
    bool multiline = false;
    for (char& ch : text) {
        if (ch == '\n' || ch == '\r') {
            ch = '\0';
            multiline = true;
            break;
        }
        if (ch == '\t')
            ch = ' ';
    }
    if (multiline)
        text.resize(text.find('\0'));
    while (text.find("  ") != std::string::npos)
        text.replace(text.find("  "), 2, " ");
    if (text.size() > max_len || multiline) {
        text = text.substr(0, max_len > 3 ? max_len - 3 : 0);
        while (!text.empty() && (text.back() == '.' || text.back() == ' '))
            text.pop_back();
        text += "...";
    }
    return text;
}

std::string format_tool_name(const std::string& name) {
    return tool_display_label(name);
}

// Clip at terminal cells and UTF-8 boundaries, never in the middle of a glyph.
static std::string clip_cells(const std::string& text, std::size_t budget) {
    auto prefix = [&](std::size_t limit) {
        std::size_t end = 0, cells = 0;
        while (end < text.size() && text[end] != '\n' && text[end] != '\r') {
            const auto lead = static_cast<unsigned char>(text[end]);
            std::size_t size = lead < 0x80 ? 1 : lead < 0xe0 ? 2 : lead < 0xf0 ? 3 : 4;
            if (end + size > text.size())
                break;
            const auto width = linenoiseDisplayWidth(text.data() + end, size);
            if (cells + width > limit)
                break;
            cells += width;
            end += size;
        }
        return end;
    };
    const auto end = prefix(budget);
    if (end == text.size())
        return text;
    return budget > 2 ? text.substr(0, prefix(budget - 2)) + " …" : "…";
}

static void render_tool_header(const std::string& name, const json& args, std::size_t reserved = 0) {
    const auto label = format_tool_name(name);
    std::string primary = tool_primary_argument(name, args);
    if (name == "bash")
        primary = args.value("cmd", args.value("command", ""));
    if (name == "search_files")
        primary = args.value("pattern", "") + " in " + args.value("path", ".");
    const std::size_t width = static_cast<std::size_t>(nebula::platform::terminal_size().cols);
    const auto overhead = label.size() + 10 + reserved;
    const auto budget = width > overhead ? width - overhead : 1;
    // Commands remain a compact overview; the approval shows the full command.
    primary = clip_cells(primary, std::min(budget, name == "bash" ? std::size_t(64) : budget));
    std::cout << c(kBlue) << "[tool]" << c(kReset) << " " << label << "(" << c(kWhite) << primary << c(kReset) << ")";
}

std::string format_approval_prompt(const std::string& prompt) {
    auto text = prompt;
    if (text.rfind("Allow tool: ", 0) == 0) {
        const auto end = text.find('\n');
        const auto name = text.substr(12, end == std::string::npos ? end : end - 12);
        const auto details = end == std::string::npos ? std::string() : text.substr(end + 1);
        auto command = details.find("Run command: ");
        const bool unsafe = command == std::string::npos && details.find("Unsafe command: ") != std::string::npos;
        if (unsafe)
            command = details.find("Unsafe command: ");
        const auto directory = details.rfind("\nDirectory: ");
        text = "Allow " + tool_display_label(name) + "?";
        if (command != std::string::npos) {
            if (directory != std::string::npos)
                text += "\n  Directory: " + details.substr(directory + 12);
            const auto begin = command + (unsafe ? 16 : 13);
            text += unsafe ? "\n  Unsafe command:\n    " : "\n  Command:\n    ";
            text += details.substr(begin, directory != std::string::npos && directory > begin ? directory - begin : std::string::npos);
        } else if (!details.empty())
            text += "\n" + details;
    }
    return text;
}

static ToolPreview make_preview(const std::string& text, std::size_t max_lines = 5, std::size_t max_cols = 96) {
    ToolPreview out;
    const std::size_t content_limit = max_lines > 1 ? max_lines - 1 : max_lines;
    std::istringstream in(text);
    std::string line;

    while (std::getline(in, line)) {
        if (!line.empty() && line.back() == '\r')
            line.pop_back();
        for (char& ch : line)
            if (ch == '\t')
                ch = ' ';
        const auto clipped = clip_cells(line, max_cols);
        if (clipped != line) {
            line = clipped;
            out.truncated = true;
        }
        if (out.lines.size() >= content_limit) {
            out.truncated = true;
            break;
        }
        out.lines.push_back(line);
    }

    if (out.lines.empty())
        out.lines.push_back("");
    return out;
}

// Exit codes from saved transcripts: a number, or the fallback (a moved
// command once stored null while it was still running).
static int exit_code_of(const json& result, int fallback) {
    return result.is_object() && result.contains("exit_code") && result["exit_code"].is_number_integer()
               ? result["exit_code"].get<int>()
               : fallback;
}

ToolPreview format_tool_result(const json& result) {
    if (!result.is_object())
        return make_preview(result.is_string() ? result.get<std::string>() : result.dump());

    if (result.contains("error") && result["error"].is_string()) {
        const auto error = result["error"].get<std::string>();
        return make_preview((result.value("declined", false) || error == "User declined this tool call")
                                ? "What should Nubols do instead?"
                                : "error: " + error);
    }
    if (result.contains("output") && (result.contains("exit_code") || result.value("running", false))) {
        const int code = exit_code_of(result, 0);
        auto preview = make_preview(result["output"].is_string() ? result["output"].get<std::string>() : result["output"].dump());
        if (code != 0)
            preview.lines.front() = "Exit " + std::to_string(code) + ": " + preview.lines.front();
        return preview;
    }
    if (result.contains("matches") && result["matches"].is_array()) {
        std::string text;
        for (const auto& match : result["matches"])
            text += match.value("path", "") + ":" + std::to_string(match.value("line", 0)) + ": " + match.value("text", "") + "\n";
        if (text.empty())
            text = "No matches";
        auto preview = make_preview(text);
        preview.truncated |= result.value("truncated", false);
        return preview;
    }
    for (const char* key : {"subagents", "changes"}) {
        if (!result.contains(key) || !result[key].is_array())
            continue;
        std::string text;
        for (const auto& item : result[key]) {
            if (!item.is_object()) {
                text += item.dump() + "\n";
                continue;
            }
            if (std::string(key) == "subagents")
                text += item.value("name", item.value("chat", "")) + " · " + item.value("state", "") +
                        (item.value("report", item.value("summary", "")).empty()
                             ? ""
                             : " · " + item.value("report", item.value("summary", ""))) +
                        "\n";
            else
                text += item.value("id", "") + " · " + item.value("path", "") + " · " + item.value("status", "") + "\n";
        }
        return make_preview(text.empty() ? "None" : text);
    }
    if (result.contains("change") && result["change"].is_object()) {
        const auto& change = result["change"];
        return make_preview(change.value("id", "") + " · " + change.value("path", "") + " · " + change.value("status", ""));
    }
    if (result.contains("untrusted_search_results")) {
        std::string text;
        const auto& search = result["untrusted_search_results"];
        for (const auto& item : search.value("results", json::array())) {
            text += item.value("title", "") + "\n" + item.value("url", "") + "\n";
            if (item.contains("snippet"))
                text += item.value("snippet", "") + "\n";
        }
        return make_preview(text.empty() ? "No results" : text);
    }
    for (const char* key : {"content", "text"})
        if (result.contains(key) && result[key].is_string()) {
            auto preview =
                make_preview(result.value("title", "").empty() ? result[key].get<std::string>()
                                                               : result.value("title", "") + "\n" + result[key].get<std::string>());
            preview.truncated |= result.value("truncated", false);
            return preview;
        }
    if (result.size() == 1) {
        json value = result.begin().value();
        return make_preview(value.is_string() ? value.get<std::string>() : value.dump());
    }

    std::string summary;
    for (const auto& [key, value] : result.items()) {
        if (key == "ok")
            continue;
        summary += key + ": " + (value.is_string() ? value.get<std::string>() : value.dump()) + "\n";
    }
    return make_preview(summary.empty() ? "Done" : summary);
}

enum class DiffKind { Equal, Remove, Add };

struct DiffLine {
    DiffKind kind;
    std::string text;
    std::size_t old_line;
    std::size_t new_line;
};

static std::vector<std::string> split_lines(const std::string& text) {
    std::vector<std::string> lines;
    std::istringstream input(text);
    std::string line;
    while (std::getline(input, line)) {
        if (!line.empty() && line.back() == '\r')
            line.pop_back();
        lines.push_back(line);
    }
    return lines;
}

static std::vector<std::size_t> lcs_prefix_lengths(const std::vector<std::string>& old_lines, std::size_t old_begin,
                                                   std::size_t old_end, const std::vector<std::string>& new_lines,
                                                   std::size_t new_begin, std::size_t new_end) {
    const std::size_t width = new_end - new_begin;
    std::vector<std::size_t> previous(width + 1, 0), current(width + 1, 0);
    for (std::size_t i = old_begin; i < old_end; ++i) {
        for (std::size_t j = 0; j < width; ++j) {
            current[j + 1] = old_lines[i] == new_lines[new_begin + j] ? previous[j] + 1 : std::max(previous[j + 1], current[j]);
        }
        std::swap(previous, current);
        std::fill(current.begin(), current.end(), 0);
    }
    return previous;
}

static std::vector<std::size_t> lcs_suffix_lengths(const std::vector<std::string>& old_lines, std::size_t old_begin,
                                                   std::size_t old_end, const std::vector<std::string>& new_lines,
                                                   std::size_t new_begin, std::size_t new_end) {
    const std::size_t width = new_end - new_begin;
    std::vector<std::size_t> previous(width + 1, 0), current(width + 1, 0);
    for (std::size_t i = old_end; i-- > old_begin;) {
        for (std::size_t j = width; j-- > 0;) {
            current[j] = old_lines[i] == new_lines[new_begin + j] ? previous[j + 1] + 1 : std::max(previous[j], current[j + 1]);
        }
        std::swap(previous, current);
        std::fill(current.begin(), current.end(), 0);
    }
    return previous;
}

// Hirschberg reconstruction gives the exact LCS with linear auxiliary memory.
static void collect_lcs(const std::vector<std::string>& old_lines, std::size_t old_begin, std::size_t old_end,
                        const std::vector<std::string>& new_lines, std::size_t new_begin, std::size_t new_end,
                        std::vector<std::pair<std::size_t, std::size_t>>& matches) {
    if (old_begin == old_end || new_begin == new_end)
        return;
    if (old_end - old_begin == 1) {
        for (std::size_t j = new_begin; j < new_end; ++j) {
            if (old_lines[old_begin] == new_lines[j]) {
                matches.emplace_back(old_begin, j);
                break;
            }
        }
        return;
    }

    const std::size_t old_mid = old_begin + (old_end - old_begin) / 2;
    const auto left = lcs_prefix_lengths(old_lines, old_begin, old_mid, new_lines, new_begin, new_end);
    const auto right = lcs_suffix_lengths(old_lines, old_mid, old_end, new_lines, new_begin, new_end);
    const std::size_t width = new_end - new_begin;
    std::size_t split = 0;
    for (std::size_t j = 1; j <= width; ++j)
        if (left[j] + right[j] > left[split] + right[split])
            split = j;

    collect_lcs(old_lines, old_begin, old_mid, new_lines, new_begin, new_begin + split, matches);
    collect_lcs(old_lines, old_mid, old_end, new_lines, new_begin + split, new_end, matches);
}

// Build a line diff from the longest common subsequence.
static std::vector<DiffLine> lcs_diff(const std::string& old_text, const std::string& new_text) {
    const auto old_lines = split_lines(old_text);
    const auto new_lines = split_lines(new_text);
    std::vector<std::pair<std::size_t, std::size_t>> matches;
    // Anchor unchanged boundaries before resolving repeated lines in the middle.
    // Otherwise equally valid LCS matches can make deletion of a duplicate block
    // look like removal of the original followed by distant unchanged context.
    std::size_t prefix = 0;
    while (prefix < old_lines.size() && prefix < new_lines.size() && old_lines[prefix] == new_lines[prefix]) {
        matches.emplace_back(prefix, prefix);
        ++prefix;
    }
    std::size_t old_end = old_lines.size(), new_end = new_lines.size();
    while (old_end > prefix && new_end > prefix && old_lines[old_end - 1] == new_lines[new_end - 1]) {
        --old_end;
        --new_end;
    }
    collect_lcs(old_lines, prefix, old_end, new_lines, prefix, new_end, matches);
    for (std::size_t i = old_end, j = new_end; i < old_lines.size(); ++i, ++j)
        matches.emplace_back(i, j);

    std::vector<DiffLine> diff;
    std::size_t i = 0, j = 0, old_no = 1, new_no = 1;
    for (const auto& match : matches) {
        while (i < match.first)
            diff.push_back({DiffKind::Remove, old_lines[i++], old_no++, new_no});
        while (j < match.second)
            diff.push_back({DiffKind::Add, new_lines[j++], old_no, new_no++});
        diff.push_back({DiffKind::Equal, old_lines[i], old_no++, new_no++});
        ++i;
        ++j;
    }
    while (i < old_lines.size())
        diff.push_back({DiffKind::Remove, old_lines[i++], old_no++, new_no});
    while (j < new_lines.size())
        diff.push_back({DiffKind::Add, new_lines[j++], old_no, new_no++});
    return diff;
}

static void render_edit_diff(const json& args) {
    const auto diff = lcs_diff(args.value("old_text", ""), args.value("new_text", ""));
    if (diff.empty())
        return;

    constexpr std::size_t context = 2;
    std::vector<bool> visible(diff.size(), false);
    for (std::size_t i = 0; i < diff.size(); ++i) {
        if (diff[i].kind == DiffKind::Equal)
            continue;
        const std::size_t begin = i > context ? i - context : 0;
        const std::size_t end = std::min(diff.size(), i + context + 1);
        std::fill(visible.begin() + begin, visible.begin() + end, true);
    }

    std::size_t width = 1;
    for (const auto& line : diff)
        width = std::max(width, std::to_string(std::max(line.old_line, line.new_line)).size());

    std::size_t omitted = 0;
    const auto render_omitted = [&] {
        if (!omitted)
            return;
        std::cout << c(kGray) << " " << std::right << std::setw(static_cast<int>(width)) << "" << "   " << omitted << " unmodified "
                  << (omitted == 1 ? "line" : "lines") << c(kReset) << "\n";
        omitted = 0;
    };
    for (std::size_t i = 0; i < diff.size(); ++i) {
        if (!visible[i]) {
            ++omitted;
            continue;
        }
        render_omitted();
        const DiffLine& line = diff[i];
        const std::size_t number = line.kind == DiffKind::Remove ? line.old_line : line.new_line;
        const char marker = line.kind == DiffKind::Remove ? '-' : line.kind == DiffKind::Add ? '+' : ' ';
        const char* text_color = line.kind == DiffKind::Remove ? kRed : line.kind == DiffKind::Add ? kGreen : kWhite;
        std::cout << c(kGray) << " " << std::right << std::setw(static_cast<int>(width)) << number << " " << c(text_color) << marker
                  << " " << line.text << c(kReset) << "\n";
    }
    render_omitted();
}

void render_tool_approval_context(const std::string& prompt, const std::string& name, const json& args) {
    if (name != "edit_file") {
        std::cout << c(kGray) << format_approval_prompt(prompt) << c(kReset) << "\r\n";
        return;
    }
    std::cout << c(kGray) << "Allow EditFile?\n";
    const auto directory = prompt.rfind("\nDirectory: ");
    if (directory != std::string::npos)
        std::cout << "  Directory: " << prompt.substr(directory + 12) << "\n";
    std::cout << "  File: " << args.value("path", "") << "\n  Change preview:\n" << c(kReset);
    render_edit_diff(args);
}

static void render_list_files(const json& args, const json& result) {
    if (!result.is_object() || !result.contains("entries") || !result["entries"].is_array())
        return;

    constexpr std::size_t max_lines = 4;
    const json& entries = result["entries"];
    const std::size_t shown = std::min(max_lines, entries.size());
    for (std::size_t i = 0; i < shown; ++i) {
        const json& entry = entries[i];
        std::string path = entry.is_object() ? entry.value("path", entry.dump()) : entry.dump();
        const auto base = std::filesystem::path(result.value("path", args.value("path", "."))).lexically_normal();
        const auto relative = std::filesystem::path(path).lexically_normal().lexically_relative(base);
        if (!relative.empty())
            path = relative.generic_string();
        if (entry.is_object() && entry.value("type", "") == "directory")
            path += "/";
        std::cout << c(kGray) << "  " << clip_cells(path, 96) << c(kReset) << "\n";
    }
    if (entries.size() > shown || result.value("truncated", false))
        std::cout << c(kGray) << "  … " << entries.size() - shown << " more entries"
                  << (result.value("truncated", false) ? " (listing truncated)" : "") << c(kReset) << "\n";
}

void render_user_message(const std::string& text) {
    std::cout << c(kPrompt) << "> " << c(kReset) << c(kUser) << compact_preview(nebula::util::without_attached_files(text), 220)
              << c(kReset) << "\n";
}

void render_assistant_message(const std::string& text) {
    std::cout << "\r";
    StreamMarkdown md("", false);
    md.feed(text);
    md.flush();
    if (!text.empty() && text.back() != '\n' && text.back() != '\r')
        std::cout << "\r\n";
}

namespace {
std::atomic<bool> thinking_hidden{false};
} // namespace

void set_thinking_hidden(bool hidden) {
    thinking_hidden = hidden;
}

void render_thinking_message(const std::string& text) {
    if (thinking_hidden)
        return;
    std::cout << "\r" << c(kGray) << "\033[3m";
    StreamMarkdown md(std::string(c(kGray)) + "\033[3m", false);
    md.feed(text);
    md.flush();
    std::cout << "\033[0m";
    if (!text.empty() && text.back() != '\n' && text.back() != '\r')
        std::cout << "\r\n";
}

// What a hook or notice told the agent, in gray under its header line.
static void render_event_input(const std::string& text) {
    const auto start = text.find_first_not_of("\r\n");
    if (start != std::string::npos)
        render_event_output(text.substr(start));
}

void render_event_message(const std::string& hook, const std::string& source, const std::string& text, bool blank_row) {
    const std::string label = hook.empty() ? source : hook;
    const auto newline = text.find_first_of("\r\n");
    std::string headline = text.substr(0, newline);
    // The header names the event; the gray text below is its input.
    std::string input = newline == std::string::npos ? std::string() : text.substr(newline);
    const std::string prefix = "Subagent '";
    const std::string separator = "' reached terminal state '";
    const auto state_start = headline.rfind(separator);
    if (headline.rfind(prefix, 0) == 0 && state_start != std::string::npos) {
        const auto end = headline.find('\'', state_start + separator.size());
        if (end != std::string::npos)
            headline = "Subagent(" + headline.substr(prefix.size(), state_start - prefix.size()) + ") Reached terminal state '" +
                       headline.substr(state_start + separator.size(), end - state_start - separator.size()) + "'";
    } else if (!label.empty()) {
        headline = label;
        input = text;
    }
    const std::size_t width = static_cast<std::size_t>(nebula::platform::terminal_size().cols);
    // Reserve the prefix and one terminal cell to prevent automatic wrapping.
    const auto budget = width > 8 ? width - 8 : 1;
    std::cout << (blank_row ? "\r\n" : "\r\033[2K") << c(kCyan) << "[hook]" << c(kReset) << " " << c(kWhite)
              << clip_cells(headline, budget) << c(kReset) << "\r\n";
    render_event_input(input);
}

static bool is_session_message(const json& message) {
    return message.value("event", "") == "message" || message.value("source", "").rfind("message:", 0) == 0;
}

// A message from another session: who sent it and what it says, without the
// routing lines written for the agent.
static void render_session_message(const json& message, bool blank_row) {
    const std::string content = message.value("content", "");
    std::string title = message.value("sender_title", "");
    std::string body = message.value("display_content", "");
    const std::string lead = "Message from session \"";
    const auto first_line = content.find('\n');
    if (title.empty() && content.rfind(lead, 0) == 0 && first_line != std::string::npos && first_line > lead.size())
        title = content.substr(lead.size(), first_line - lead.size() - 1);
    if (body.empty()) {
        body = first_line == std::string::npos ? content : content.substr(first_line + 1);
        const auto footer = body.rfind("\n\nSent by session \"");
        if (footer != std::string::npos)
            body.erase(footer);
    }
    render_event_message("", "", "Message from " + (title.empty() ? std::string("another session") : title) + "\n" + body, blank_row);
}

bool first_live_notice(const json& message) {
    // A message to the open chat reaches the TUI twice: as the queued event
    // that starts its turn, then as the notice that turn takes.
    static std::mutex mutex;
    static std::set<std::string> shown;
    const std::string source = message.value("source", "");
    const bool notice = source.rfind("terminal:", 0) == 0 || source.rfind("message:", 0) == 0 ||
                        (source.rfind("subagent:", 0) == 0 && source.find('#') != std::string::npos);
    if (!notice)
        return true;
    std::lock_guard<std::mutex> lock(mutex);
    return shown.insert(source).second;
}

void render_notice_message(const json& message, bool blank_row) {
    if (is_session_message(message)) {
        render_session_message(message, blank_row);
        return;
    }
    // A finished terminal or subagent is a hook like any other: its headline
    // in the header, then what Nubols told the agent.
    render_event_message("", "", message.value("content", ""), blank_row);
}

void render_event(const json& message, bool blank_row) {
    const std::string kind = message.value("event", "");
    if (kind == "terminal" || kind == "subagent" || is_session_message(message))
        render_notice_message(message, blank_row);
    else
        render_event_message(message.value("hook", ""), message.value("source", ""), message.value("content", ""), blank_row);
}

void render_event_output(const std::string& text) {
    if (text.empty())
        return;
    const std::size_t width = static_cast<std::size_t>(nebula::platform::terminal_size().cols);
    const auto preview = make_preview(text, 5, width > 3 ? width - 3 : 1);
    for (const auto& line : preview.lines)
        std::cout << c(kGray) << "  " << line << c(kReset) << "\r\n";
    if (preview.truncated)
        std::cout << c(kGray) << "  ..." << c(kReset) << "\r\n";
}

void render_tool_call_pending(const std::string& name, const json& args, const std::string& status) {
    render_tool_header(name, args, status.empty() ? 0 : linenoiseDisplayWidth(status.data(), status.size()) + 3);
    if (!status.empty()) {
        const char* status_color = status == "Awaiting permission" ? kWarn : status == "Cancelling" ? kStop : kBlue;
        std::cout << c(kGray) << " · " << c(status_color) << status << c(kReset);
    }
    std::cout << std::flush;
}

void render_tool_call_result(const std::string& name, const json& args, const json& result, bool clear_line,
                             const std::string& approval_context, bool edit_previewed) {
    if (clear_line)
        std::cout << "\r\033[2K";
    const bool success = result.is_object() && !result.contains("error");
    std::string summary;
    bool compact = false;
    if (success && name == "read_file") {
        compact = true;
        summary = "Read";
        if (result.contains("line_start") && result.contains("line_end")) {
            const auto start = result.value("line_start", 0LL), end = result.value("line_end", 0LL);
            summary += " · " + std::to_string(end >= start && end ? end - start + 1 : 0) + " lines";
            if (start > 1)
                summary += " · lines " + std::to_string(start) + "–" + std::to_string(end);
        }
    } else if (success && (name == "load_skill" || name == "load_mcp")) {
        compact = true;
        summary = "Loaded";
    } else if (success && name == "create_subagent") {
        compact = true;
        summary = result.value("started", false) ? "Started" : "Created";
    } else if (success && name == "list_files" && result.contains("entries") && result["entries"].is_array()) {
        summary = std::to_string(result["entries"].size()) + (result["entries"].size() == 1 ? " entry" : " entries");
        if (result.value("truncated", false))
            summary += " (partial)";
    } else if (success && name == "bash" && result.value("running", false)) {
        summary = "Running in terminal '" + result.value("terminal", std::string()) + "'";
    } else if (success && name == "bash" && result.contains("exit_code")) {
        summary = result.value("cancelled", false)   ? "Cancelled"
                  : result.value("timed_out", false) ? "Timed out"
                                                     : "Exit " + std::to_string(exit_code_of(result, -1));
    }
    render_tool_header(name, args, summary.empty() ? 0 : linenoiseDisplayWidth(summary.data(), summary.size()) + 3);
    if (!summary.empty()) {
        const bool non_zero_exit = name == "bash" && result.contains("exit_code") && exit_code_of(result, 0) != 0;
        const char* summary_color = (!success || result.value("timed_out", false) || non_zero_exit) ? kOff
                                    : result.value("cancelled", false)                              ? kStop
                                    : (name == "bash" && result.value("running", false))            ? kBlue
                                                                                                    : kSuccess;
        std::cout << c(kGray) << " · " << c(summary_color) << summary << c(kReset);
    }
    std::cout << "\n" << approval_context;
    if (!compact) {
        // Exit status is already on the header, so the preview needs no extra row.
        if (success && name == "bash") {
            const auto preview = format_tool_result(result);
            if (!result.value("output", "").empty()) {
                for (const auto& line : preview.lines)
                    std::cout << c(kGray) << "  " << line << c(kReset) << "\n";
                if (preview.truncated)
                    std::cout << c(kGray) << "  ..." << c(kReset) << "\n";
            }
        } else
            render_tool_result_body(name, args, result, false, edit_previewed);
    }
    if (result.is_object() && result.contains("log_path"))
        std::cout << c(kGray) << "[Full log: " << result["log_path"].get<std::string>() << "]" << c(kReset) << "\n";
}

void render_tool_result_body(const std::string& name, const json& args, const json& result, bool streamed, bool edit_previewed) {
    const bool error = result.is_object() && result.contains("error");
    if (!error && (name == "read_file" || name == "load_skill" || name == "load_mcp")) {
        std::cout << c(kGray) << "  " << (name == "read_file" ? "Read" : "Loaded") << c(kReset) << "\n";
        return;
    }
    if (streamed && !error) {
        if (result.contains("exit_code"))
            std::cout << c(kGray) << "  Exit " << result["exit_code"] << c(kReset) << "\n";
        return;
    }
    if (!error && name == "edit_file") {
        if (edit_previewed) {
            std::cout << c(kGray) << "  Applied" << c(kReset) << "\n";
            return;
        }
        render_edit_diff(args);
        return;
    }
    if (!error && name == "list_files") {
        render_list_files(args, result);
        return;
    }

    if (!error && name == "bash" && result.is_object() && result.value("output", "").empty() && result.contains("exit_code")) {
        std::cout << c(kGray) << "  Exit " << result["exit_code"] << c(kReset) << "\n";
        return;
    }
    if (!error && name == "send_message" && result.is_object()) {
        // Who it went to, by title, and what it said on one line.
        const std::string fallback = args.is_object() ? args.value("session", "") : "";
        const std::string title = result.value("title", fallback);
        std::string message = args.is_object() ? args.value("message", "") : "";
        for (char& ch : message)
            if (ch == '\n' || ch == '\r' || ch == '\t')
                ch = ' ';
        const std::size_t width = static_cast<std::size_t>(nebula::platform::terminal_size().cols);
        const auto budget = width > 14 ? width - 14 : 1;
        std::cout << c(kGray) << "  title: " << clip_cells(title, budget) << c(kReset) << "\n";
        if (!message.empty())
            std::cout << c(kGray) << "  message: " << clip_cells(message, budget) << c(kReset) << "\n";
        return;
    }
    ToolPreview preview = format_tool_result(result);
    for (const auto& line : preview.lines)
        std::cout << c(kGray) << "  " << line << c(kReset) << "\n";
    if (preview.truncated)
        std::cout << c(kGray) << "  ..." << c(kReset) << "\n";
    if (!error && name == "bash" && result.is_object() && !result.value("running", false) && exit_code_of(result, -1) == 0)
        std::cout << c(kGray) << "  Exit 0" << c(kReset) << "\n";
}

static const json* find_tool_result(const json& messages, std::size_t use_index) {
    if (!messages[use_index].contains("id"))
        return nullptr;
    std::string id = messages[use_index].value("id", "");
    for (std::size_t i = use_index + 1; i < messages.size(); ++i) {
        const json& msg = messages[i];
        if (msg.value("role", "") != "tool_result")
            continue;
        if (msg.value("id", "") == id)
            return &msg;
    }
    return nullptr;
}

std::size_t recent_messages_start(const json& messages, std::size_t conversation_messages) {
    if (!messages.is_array() || messages.empty())
        return 0;
    std::size_t seen = 0;
    std::size_t start = messages.size();
    for (std::size_t i = messages.size(); i > 0; --i) {
        const json& msg = messages[i - 1];
        const std::string role = msg.value("role", "");
        if (role == "command")
            continue;
        if (role == "user" && msg.value("command_input", false))
            continue;
        start = i - 1;
        if (role == "user" || role == "assistant") {
            ++seen;
            if (seen >= conversation_messages)
                break;
        }
    }
    return start;
}

void render_message_slice(const json& messages, std::size_t start, std::size_t end, bool full_users) {
    if (!messages.is_array() || messages.empty() || start >= messages.size())
        return;
    end = std::min(end, messages.size());
    if (start >= end)
        return;

    std::cout << "\n";
    bool printed_any = false;
    for (std::size_t i = start; i < end; ++i) {
        const json& msg = messages[i];
        std::string role = msg.value("role", "message");

        if (role == "command")
            continue;
        if (role == "user" && msg.value("command_input", false))
            continue;

        if (role == "user") {
            const auto text = msg.value("display_content", msg.value("content", ""));
            if (printed_any)
                std::cout << "\r\n";
            if (full_users) {
                std::cout << c(kPrompt) << "> " << c(kReset) << c(kUser) << text << c(kReset) << "\n";
            } else
                render_user_message(text);
            printed_any = true;
        } else if (role == "assistant") {
            render_assistant_message(msg.value("content", ""));
            if (msg.value("stopped", false))
                std::cout << c(kGray) << "[Stopped - partial response saved]" << c(kReset) << "\n";
            printed_any = true;
        } else if (role == "thinking") {
            render_thinking_message(msg.value("content", ""));
            printed_any = true;
        } else if (role == "event" &&
                   (msg.value("event", "") == "terminal" || msg.value("event", "") == "subagent" || is_session_message(msg))) {
            render_notice_message(msg);
            printed_any = true;
        } else if (role == "event" && msg.value("event", "") == "run_error") {
            std::cout << c(kRed) << "[error] " << msg.value("content", "");
            if (const auto hint = provider_setup_hint(msg.value("provider_setup", "")); !hint.empty())
                std::cout << " " << hint;
            std::cout << c(kReset) << "\n";
            printed_any = true;
        } else if (role == "event") {
            if (!msg.value("silent", false) &&
                !(msg.value("hook", "") == "workspace" && msg.value("passive", false) && !msg.value("change_id", "").empty())) {
                render_event_message(msg.value("hook", ""), msg.value("source", ""), msg.value("content", ""));
                printed_any = true;
            }
        } else if (role == "shell") {
            render_tool_call_result("bash", json{{"cmd", msg.value("cmd", "")}},
                                    json{{"exit_code", exit_code_of(msg, 0)}, {"output", msg.value("output", "")}});
            printed_any = true;
        } else if (role == "tool_use") {
            const json* result = find_tool_result(messages, i);
            if (result) {
                render_tool_call_result(msg.value("name", "tool"), msg.value("args", json::object()),
                                        result->value("result", json::object()));
            } else {
                render_tool_call_pending(msg.value("name", "tool"), msg.value("args", json::object()));
                std::cout << "\n";
            }
            printed_any = true;
        } else if (role == "tool_result") {
            bool rendered = false;
            for (std::size_t j = start; j < i; ++j)
                if (msg.contains("id") && messages[j].contains("id") && messages[j].value("role", "") == "tool_use" &&
                    messages[j].value("id", "") == msg.value("id", ""))
                    rendered = true;
            if (rendered)
                continue;
            render_tool_call_result(msg.value("name", "tool"), json::object(), msg.value("result", json::object()));
            printed_any = true;
        } else {
            std::cout << c(kGray) << msg.value("name", role) << "  " << c(kReset) << compact_preview(msg.dump(), 220) << "\n";
            printed_any = true;
        }
    }
    std::cout << "\n";
}

void render_recent_messages(const json& messages, std::size_t count, bool full_users) {
    if (!messages.is_array() || messages.empty())
        return;
    const std::size_t start = recent_messages_start(messages, count);
    render_message_slice(messages, start, messages.size(), full_users);
}

} // namespace tui

namespace tui {

void buffer_run_event(BufferedRunOutput& output, const json& event) {
    const auto type = event.value("type", "");
    if (type == "text")
        output.text += event.value("content", "");
    else if (type == "thinking")
        output.thinking += event.value("content", "");
    else if (type == "tool_call")
        output.tools.push_back({event.value("name", ""), event.value("args", nebula::Json::object()), nebula::Json::object(), false});
    else if (type == "tool_result") {
        const auto name = event.value("name", "");
        const auto result = event.value("result", nebula::Json::object());
        for (auto it = output.tools.rbegin(); it != output.tools.rend(); ++it)
            if (it->name == name && !it->has_result) {
                it->result = result;
                it->has_result = true;
                return;
            }
        output.tools.push_back({name, nebula::Json::object(), result, true});
    }
}
} // namespace tui
