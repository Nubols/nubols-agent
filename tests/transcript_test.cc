#include "tui/colors.hpp"
#include "tui/markdown.hpp"
#include "tui/transcript.hpp"
#include "util/tool_display.hpp"

#include <cstdlib>
#include <iostream>
#include <regex>
#include <sstream>
#include <string>

namespace {

void require(bool condition, const std::string& message) {
    if (condition)
        return;
    std::cerr << "FAIL: " << message << "\n";
    std::exit(1);
}

std::string render(const std::string& name, const json& args, const json& result) {
    std::ostringstream output;
    std::streambuf* previous = std::cout.rdbuf(output.rdbuf());
    tui::render_tool_call_result(name, args, result);
    std::cout.rdbuf(previous);
    return output.str();
}

} // namespace

int main(int argc, char**) {
    if (argc > 1) {
        tui::StreamMarkdown md;
        const std::string text = "| Name | Size | Type |\n|---|---|---|\n| AGENTS.md | 14.6 KB | Markdown |\n| 界界.cc | 370 B | "
                                 "Source |\n| nubols | 5.3 MB | Binary |\n";
        for (char ch : text)
            md.feed(std::string(1, ch));
        md.flush();
        return 0;
    }
    {
        // A bash command moved to a background terminal has no exit code yet;
        // older transcripts stored it as null.
        const json args = {{"cmd", "bash count.sh"}};
        const auto moved = render("bash", args, {{"output", "1\n"}, {"running", true}, {"terminal", "count"}});
        require(moved.find("Running in terminal 'count'") != std::string::npos && moved.find("Exit") == std::string::npos,
                "a moved command shows where it runs: " + moved);
        const auto legacy =
            render("bash", args, {{"output", "1\n"}, {"exit_code", nullptr}, {"running", true}, {"terminal", "count"}});
        require(legacy.find("Running in terminal 'count'") != std::string::npos, "a stored null exit code renders");
    }
    {
        std::ostringstream output;
        auto* previous = std::cout.rdbuf(output.rdbuf());
        tui::StreamMarkdown markdown;
        markdown.feed("# Partial heading");
        require(output.str().find("Partial heading") != std::string::npos, "headings stream before their newline");
        markdown.feed("\n```cpp\nint value");
        require(output.str().find("int value") != std::string::npos, "code streams before its newline");
        markdown.feed(" = 1;\n```  \n");
        markdown.flush();
        std::cout.rdbuf(previous);
        require(output.str().find(" = 1;") != std::string::npos, "code fragments stay in order");
        require(output.str().find("```") == std::string::npos, "closing fences stay hidden");
    }
    {
        std::ostringstream output;
        auto* previous = std::cout.rdbuf(output.rdbuf());
        tui::StreamMarkdown md;
        const std::string input = "## Section\n\n- First\n- Second\n\n\nParagraph\n\n\n```text\n  retained indent\n\nend\n```\n";
        for (char ch : input)
            md.feed(std::string(1, ch));
        md.flush();
        std::cout.rdbuf(previous);
        const auto clean = std::regex_replace(output.str(), std::regex("\033\\[[0-?]*[ -/]*[@-~]"), "");
        require(clean.find("Section\r\n- First") != std::string::npos, "heading content has no blank separator");
        require(clean.find("\r\n\r\n\r\n") == std::string::npos, "prose blank lines are bounded");
        require(clean.find("Paragraph\r\n 1 │   retained indent\r\n 2 │ \r\n 3 │ end") != std::string::npos,
                "code retains line numbers with one less padding column and no blank gap above");
        require(clean.find("\r\n  1") == std::string::npos, "single-digit line numbers have only one leading space");
    }
    {
        std::ostringstream output;
        auto* previous = std::cout.rdbuf(output.rdbuf());
        tui::StreamMarkdown md;
        const std::string sample = "## Using `Bash` safely\n\nRun `pwd` now.\n**Inspect `main.cc`**\n### Details\n";
        for (char ch : sample)
            md.feed(std::string(1, ch));
        md.flush();
        std::cout.rdbuf(previous);
        const auto styled = output.str();
        require(styled.find(std::string("\033[1m") + tui::kHeading + "Using ") != std::string::npos, "headings use bold muted sky");
        require(styled.find(std::string(tui::kHeadingCode) + "Bash" + tui::kHeading + " safely") != std::string::npos,
                "heading code keeps the original blue and restores heading color");
        require(styled.find(std::string(tui::kInlineCode) + "pwd\033[0m") != std::string::npos,
                "body inline code uses plain distinct light blue");
        require(styled.find(std::string(tui::kHeadingCode) + "main.cc") != std::string::npos,
                "bold heading code keeps the original blue");
        require(styled.find(std::string("\033[1m") + tui::kHeading + "Details") != std::string::npos, "minor headings use muted sky");
    }
    {
        std::ostringstream output;
        auto* previous = std::cout.rdbuf(output.rdbuf());
        tui::StreamMarkdown md;
        for (char ch : std::string(
                 "Intro:\n\n1. First\n- Second\n  2) Nested\n* Third\n+ Fourth\n1.2 version\n---\n## 4. Title\n```\n1. code\n```"))
            md.feed(std::string(1, ch));
        md.flush();
        std::cout.rdbuf(previous);
        const auto styled = output.str();
        for (const auto& marker : {"1.", "-", "2)", "•", "+"})
            require(styled.find(std::string(tui::kListMarker) + marker + tui::kReset) != std::string::npos,
                    "ordinary list markers use steel blue across streaming chunks");
        require(styled.find(std::string(tui::kListMarker) + "1.2") == std::string::npos, "decimal prose is not a list marker");
        require(styled.find(std::string(tui::kListMarker) + "4.") == std::string::npos,
                "numbered headings retain their heading style");
        const auto clean = std::regex_replace(styled, std::regex("\033\\[[0-?]*[ -/]*[@-~]"), "");
        require(clean.find("Intro:\r\n\r\n1. First") != std::string::npos, "source blank lines before lists are preserved");
    }
    {
        auto table = [](const std::string& text, size_t chunk) {
            std::ostringstream output;
            auto* previous = std::cout.rdbuf(output.rdbuf());
            tui::StreamMarkdown md;
            for (size_t i = 0; i < text.size(); i += chunk)
                md.feed(text.substr(i, chunk));
            md.flush();
            std::cout.rdbuf(previous);
            return std::regex_replace(output.str(), std::regex("\033\\[[0-?]*[ -/]*[@-~]"), "");
        };
        const std::string input =
            "Before\n| Name | Size | Type |\n|---|---|---|\n| a.cc | 2 KB | Source |\n| longer.cc | 12 KB | Source |\n\nAfter";
        const std::string expected =
            "Before\r\nName        Size  Type  \r\na.cc        2 KB  Source\r\nlonger.cc  12 KB  Source\r\n\r\nAfter";
        for (const auto& separator : {std::string(""), std::string("\n"), std::string("\n\n")}) {
            const auto rendered = table("**Title**\n| A | B |\n|---|---|\n| x | y |\n" + separator + "After", 1);
            require(rendered.find("x   y \r\n\r\nAfter") != std::string::npos,
                    "tables have one blank separator after headings, with or without source blank lines");
            require(rendered.find("\r\n\r\n\r\nAfter") == std::string::npos, "table separators do not duplicate source blank lines");
        }
        require(table(input, input.size()) == expected, "three-column tables infer numeric alignment without a margin");
        for (size_t chunk : {size_t(1), size_t(2), size_t(7)})
            require(table(input, chunk) == expected, "tables are independent of streamed chunk boundaries");
        require(table("| Left | Right | Center |\n|:---|---:|:---:|\n| x | y | z |", 1) ==
                    "Left  Right  Center\r\nx         y    z   \r\n",
                "explicit Markdown alignment and unterminated final rows");
        require(table("| A | B |\n|---|---|\n| a\\|b | `c|d` |\n", 1) == "A    B  \r\na|b  c|d\r\n",
                "escaped and inline-code pipes stay inside cells");
        require(table("| A | B |\nNot a separator\n", 1) == "| A | B |\r\nNot a separator\r\n", "non-table pipe text is preserved");
        require(table("```\n| A | B |\n|---|---|\n```\n", 1).find("|---|---|") != std::string::npos,
                "fenced table examples remain code");
        require(table("  | A | B |\n  |---|---|\n  | x | y |", 1) == "A   B \r\nx   y \r\n",
                "up to three source indentation spaces do not add a table margin");
        require(table("| A | B |\n|---|---|\n| file_name_test | 3 |\n", 1).find("file_name_test") != std::string::npos,
                "underscores inside filenames are preserved");
        require(table("See [test.log](file:///home/jorge/test.log) and [docs](https://example.com) and [plain]\n", 1) ==
                    "See test.log and docs and [plain]\r\n",
                "markdown links render their label and preserve non-link brackets");
        require(table("| File |\n|---|\n| [test.log](file:///home/jorge/test.log) |\n", 1).find("test.log") != std::string::npos &&
                    table("| File |\n|---|\n| [test.log](file:///home/jorge/test.log) |\n", 1).find("file://") == std::string::npos,
                "markdown links inside table cells strip raw URLs");
        std::string long_table = "| Item |\n|---|\n";
        for (int i = 0; i < 255; ++i)
            long_table += "| item-" + std::to_string(i) + " |\n";
        const auto long_output = table(long_table, 1);
        require(long_output.find("item-254") != std::string::npos &&
                    long_output.find("Item", long_output.find("Item") + 1) == std::string::npos,
                "bounded table batches do not add an orphan header at flush");
        require(table("| Name | Size |\n|---|---|\n| 界界 | 3 |\n", 1) == "Name  Size\r\n界界     3\r\n",
                "table alignment uses terminal cells for wide Unicode");
    }
    require(tui::format_tool_name("read_file") == "ReadFile", "snake-case tool label");
    require(tui::format_tool_name("load_mcp") == "LoadMCP", "MCP acronym label");

    const std::string read =
        render("read_file", {{"path", "src/main.cc"}, {"line_start", 40}}, {{"ok", true}, {"content", "secret file contents"}});
    require(read == "[tool] ReadFile(src/main.cc) · Read\n", "successful reads hide file contents");
    const auto range = render("read_file", {{"path", "a.cc"}}, {{"line_start", 10}, {"line_end", 14}, {"content", "hidden"}});
    require(range == "[tool] ReadFile(a.cc) · Read · 5 lines · lines 10–14\n",
            "read summaries report the returned range without file content");
    require(render("create_subagent", {{"name", "survey"}}, {{"started", true}, {"chat", "sub-survey"}}) ==
                "[tool] CreateSubagent(survey) · Started\n",
            "subagent success avoids verbose metadata");
    require(read.find("line_start") == std::string::npos, "secondary arguments stay hidden");

    require(tool_primary_argument("inspect_configuration", {{"documentation", "agents"}}) == "documentation=\"agents\"",
            "documentation topic appears in shared tool header");
    require(tool_primary_argument("inspect_configuration", {{"documentation", ""}}) == "documentation=\"\"",
            "explicit empty documentation is visible");
    require(tool_primary_argument("configure", {{"changes", {{"hooks", false}}}}) == "{\"hooks\":false}",
            "configuration changes appear in shared tool header");

    const std::string skill = render("load_skill", {{"name", "code-review"}}, {{"content", "large prompt"}});
    require(skill == "[tool] LoadSkill(code-review) · Loaded\n", "skill loading has no output");

    const std::string mcp = render("load_mcp", {{"name", "github"}}, {{"loaded", true}, {"tools", 12}});
    require(mcp == "[tool] LoadMCP(github) · Loaded\n", "MCP loading has no output");

    const std::string listed = render("list_files", {{"path", "."}, {"glob", "src/tools/web_search.cc"}, {"recursive", true}},
                                      {{"ok", true},
                                       {"path", "."},
                                       {"entries", {{{"path", "./src/tools/web_search.cc"}, {"size", 36618}, {"type", "file"}}}},
                                       {"truncated", false}});
    require(listed == "[tool] ListFiles(src/tools/web_search.cc) · 1 entry\n"
                      "  src/tools/web_search.cc\n",
            "file listing shows its effective target and clean matched paths");

    const std::string directory = render("list_files", {{"path", "/home/user"}, {"glob", "*"}},
                                         {{"ok", true}, {"entries", json::array()}, {"truncated", false}});
    require(directory == "[tool] ListFiles(/home/user) · 0 entries\n",
            "a wildcard directory listing labels the directory, not path/*");

    const std::string bash = render("bash", {{"cmd", "python fib.py"}}, {{"exit_code", 0}, {"output", "1\n1\n2\n3\n5\n"}});
    require(bash == "[tool] Bash(python fib.py) · Exit 0\n  1\n  1\n  2\n  3\n  ...\n",
            "bash output is indented, gray-compatible, and compact");

    const std::string edit =
        render("edit_file",
               {{"path", "src/value.cc"}, {"old_text", "a\nb\nc\nold\nd\ne\nf\ng\n"}, {"new_text", "a\nb\nc\nnew\nd\ne\nf\ng\n"}},
               {{"ok", true}, {"action", "updated"}});
    require(edit.find("[tool] EditFile(src/value.cc)\n") == 0, "edit header");
    require(edit.find("4 - old") != std::string::npos, "LCS diff shows removal");
    require(edit.find("4 + new") != std::string::npos, "LCS diff shows addition");
    require(edit.find("1 unmodified line") != std::string::npos && edit.find("2 unmodified lines") != std::string::npos,
            "distant unchanged lines collapse with exact counts");
    require(edit.find("2   b") != std::string::npos && edit.find("3   c") != std::string::npos &&
                edit.find("5   d") != std::string::npos && edit.find("6   e") != std::string::npos &&
                edit.find("7   f") == std::string::npos,
            "unified diff displays exactly two context lines around a replacement");
    require(edit.find("4 - old") < edit.find("4 + new") && edit.find("4 + new") < edit.find("5   d"),
            "replacement lines stay together before subsequent unchanged context");
    require(edit.find("1   a") == std::string::npos, "top context stays short");
    require(edit.find("8   g") == std::string::npos, "bottom context stays short");
    const auto repeated =
        render("edit_file",
               {{"path", "agent.md"},
                {"old_text", "---\nmodel: mock\n\n---\nmodel: mock\n\ntools:\n  bash: ask\n  read_file: allow\n---\nBody\n"},
                {"new_text", "---\nmodel: mock\n\ntools:\n  bash: ask\n  read_file: allow\n---\nBody\n"}},
               {{"ok", true}});
    require(repeated.find("1 - ---") == std::string::npos && repeated.find("4 - ---") != std::string::npos,
            "duplicate removal preserves matching prefix instead of deleting the original");
    require(repeated.find("7 -") == std::string::npos && repeated.find("4   tools:") != std::string::npos,
            "unchanged suffix stays anchored beside the deletion");
    require(repeated.find("  4 - ---") != std::string::npos && repeated.find("   4 - ---") == std::string::npos,
            "single-digit numbers have two leading spaces with a two-digit gutter");
    const auto gutter = render(
        "edit_file",
        {{"path", "agent.md"}, {"old_text", "a\nb\nc\nd\ne\nf\ng\nh\ni\nold\n"}, {"new_text", "a\nb\nc\nd\ne\nf\ng\nh\ni\nnew\n"}},
        {{"ok", true}});
    require(gutter.find("\n 10 - old\n") != std::string::npos && gutter.find("\n  9   i\n") != std::string::npos,
            "two-digit numbers have one leading space and align with shorter numbers");

    const std::string error = render("read_file", {{"path", "missing"}}, {{"error", "cannot open: missing"}});
    require(error.find("  error: cannot open: missing\n") != std::string::npos, "errors remain visible for otherwise silent tools");

    {
        std::ostringstream output;
        auto* previous = std::cout.rdbuf(output.rdbuf());
        tui::render_tool_call_pending("bash", {{"cmd", "echo hi"}});
        std::cout << "\nhi\n";
        tui::render_tool_result_body("bash", {}, {{"exit_code", 0}, {"output", "hi\n"}}, true);
        std::cout.rdbuf(previous);
        require(output.str() == "[tool] Bash(echo hi)\nhi\n  Exit 0\n",
                "live completion does not duplicate the header or streamed output");
    }
    const auto approval = tui::format_approval_prompt("Allow tool: Bash\n\nRun command: echo hi\necho bye\nDirectory: /tmp");
    require(approval == "Allow Bash?\n  Directory: /tmp\n  Command:\n    echo hi\necho bye",
            "approval retains the entire command without repeating the title");
    require(tui::format_approval_prompt("Allow tool: edit_file\nArguments: {}") == "Allow EditFile?\nArguments: {}",
            "generic approvals share the question format");
    {
        std::ostringstream output;
        auto* previous = std::cout.rdbuf(output.rdbuf());
        const json args = {{"path", "a"}, {"old_text", "old"}, {"new_text", "new"}};
        tui::render_tool_approval_context("Allow tool: edit_file\nArguments: repeated\nDirectory: /tmp", "edit_file", args);
        tui::render_tool_result_body("edit_file", args, {{"ok", true}}, false, true);
        std::cout.rdbuf(previous);
        require(output.str().find("Arguments:") == std::string::npos, "edit approval hides duplicate raw arguments");
        require(output.str().find("1 - old") == output.str().rfind("1 - old"), "approved edit diff appears once");
        require(output.str().find("  Applied") != std::string::npos, "edit completion acknowledges the shown preview");
    }
    const auto failed = tui::format_tool_result({{"error", "failure"}, {"content", "success"}});
    require(failed.lines.front() == "error: failure", "errors take precedence over content");
    const auto search = render("search_files", {{"pattern", "needle"}, {"path", "src"}},
                               {{"matches", {{{"path", "src/a.cc"}, {"line", 7}, {"text", "needle"}}}}});
    require(search == "[tool] SearchFiles(needle in src)\n  src/a.cc:7: needle\n", "searches show the pattern and readable matches");
    const auto listing =
        render("list_files", {{"path", "/repo"}}, {{"path", "/repo"}, {"entries", {{{"path", "/repo/src"}, {"type", "directory"}}}}});
    require(listing == "[tool] ListFiles(/repo) · 1 entry\n  src/\n", "listing paths are relative and directories marked");
    {
        const json messages = json::array({{{"role", "tool_use"}, {"name", "read_file"}, {"id", "a"}, {"args", {{"path", "a"}}}},
                                           {{"role", "tool_use"}, {"name", "read_file"}, {"id", "b"}, {"args", {{"path", "b"}}}},
                                           {{"role", "tool_result"}, {"id", "a"}, {"result", {{"content", "a"}}}},
                                           {{"role", "tool_result"}, {"id", "b"}, {"result", {{"content", "b"}}}}});
        std::ostringstream output;
        auto* previous = std::cout.rdbuf(output.rdbuf());
        tui::render_recent_messages(messages);
        std::cout.rdbuf(previous);
        require(output.str().find("[tool] Tool(") == std::string::npos, "interleaved tool results are not replayed twice");
    }
    {
        const json messages = json::array({{{"role", "user"}, {"content", "First"}},
                                           {{"role", "assistant"}, {"content", "Previous answer"}},
                                           {{"role", "user"}, {"content", "Second\nfull multiline text"}},
                                           {{"role", "assistant"}, {"content", "Next answer"}}});
        std::ostringstream output;
        auto* previous = std::cout.rdbuf(output.rdbuf());
        tui::render_recent_messages(messages, messages.size(), true);
        std::cout.rdbuf(previous);
        require(output.str().find("Previous answer\r\n\r\n> Second\nfull multiline text\n\rNext answer") != std::string::npos,
                "full history separates user turns and leaves their answers adjacent");
    }
    {
        const json messages =
            json::array({{{"role", "assistant"}, {"content", "Saved answer"}}, {{"role", "user"}, {"content", "Next prompt"}}});
        std::ostringstream output;
        auto* previous = std::cout.rdbuf(output.rdbuf());
        tui::render_recent_messages(messages, 4);
        std::cout.rdbuf(previous);
        require(output.str().find("Saved answer\r\n\r\n> Next prompt") != std::string::npos,
                "resume recap separates saved assistant answers from the next prompt");
    }
    {
        require(tui::compact_preview("Finished.\nMore context", 80) == "Finished...",
                "preview never combines sentence period with a three-dot ellipsis");
        std::ostringstream output;
        auto* previous = std::cout.rdbuf(output.rdbuf());
        tui::render_event_message(
            "", "subagent:scan",
            "Subagent 'scan' reached terminal state 'failed'.\n\nSummary:\nUnsupported model.\n\nInternal event.");
        std::cout.rdbuf(previous);
        const auto clean = std::regex_replace(output.str(), std::regex("\033\\[[0-?]*[ -/]*[@-~]"), "");
        require(clean.rfind("\r\n[hook] Subagent(scan) Reached terminal state 'failed'\r\n", 0) == 0,
                "hook shows one separator and a complete headline");
        require(clean.find("Unsupported model.") != std::string::npos, "the hook's input follows its header: " + clean);
    }
    {
        std::ostringstream output;
        auto* previous = std::cout.rdbuf(output.rdbuf());
        tui::render_event_output("One\nTwo\nThree\nFour\nFive\nSix");
        tui::render_event_message("", "", std::string(200, 'x'));
        std::cout.rdbuf(previous);
        const auto clean = std::regex_replace(output.str(), std::regex("\033\\[[0-?]*[ -/]*[@-~]"), "");
        require(clean.find("  One\r\n  Two\r\n  Three\r\n  Four\r\n  ...\r\n") == 0 && clean.find("Five") == std::string::npos,
                "hook output uses bounded Bash-style preview");
        require(clean.find(std::string(93, 'x')) == std::string::npos, "hook header clips at the terminal width rather than wrapping");
    }
    {
        std::ostringstream output;
        auto* previous = std::cout.rdbuf(output.rdbuf());
        const std::string quote = "A feature-rich terminal application " + std::string(180, 'x');
        tui::render_assistant_message("> **" + quote + "**\n\nThe complexity is **behavioral and state-related**.\n");
        tui::render_assistant_message("Unclosed **literal");
        std::cout.rdbuf(previous);
        const auto clean = std::regex_replace(output.str(), std::regex("\033\\[[0-?]*[ -/]*[@-~]"), "");
        require(clean.find(quote) != std::string::npos && clean.find(quote, clean.find(quote) + quote.size()) == std::string::npos,
                "wrapped saved quote is emitted exactly once");
        require(clean.find("complexity is behavioral and state-related.") != std::string::npos,
                "saved inline formatting removes raw markers without duplication");
        require(clean.find("Unclosed **literal") != std::string::npos, "completed renderer preserves unmatched delimiters");
        require(!std::regex_search(output.str(), std::regex("\033\\[[0-9]+D")),
                "completed Markdown never rewinds across wrapped terminal rows");
    }
    {
        // Issue #1: relative/local links in headings, bold headings, and tables.
        std::ostringstream output;
        auto* previous = std::cout.rdbuf(output.rdbuf());
        tui::render_assistant_message("# See [phase-0.md](./docs/phase-0.md)\n\n"
                                      "**[probe.cpp](./tools/probe.cpp)**\n\n"
                                      "| File | Purpose |\n"
                                      "|---|---|\n"
                                      "| [phase-0.md](./docs/phase-0.md) | Research |\n");
        std::cout.rdbuf(previous);
        const auto clean = std::regex_replace(output.str(), std::regex("\033\\[[0-?]*[ -/]*[@-~]"), "");
        require(clean.find("See phase-0.md") != std::string::npos, "heading renders relative markdown link");
        require(clean.find("probe.cpp") != std::string::npos && clean.find("./tools/probe.cpp") == std::string::npos,
                "bold heading renders relative markdown link");
        require(clean.find("./docs/phase-0.md") == std::string::npos, "table cell strips raw relative link target");
    }
    {
        // Issue #2: colored circle emoji (U+1F7E1, U+1F7E2) match U+26AA display width in tables.
        std::ostringstream output;
        auto* previous = std::cout.rdbuf(output.rdbuf());
        tui::StreamMarkdown md("", false);
        md.feed("| Task | Status |\n|---|---|\n| R1 | 🟡 Started |\n| R2 | 🟢 Done |\n| R3 | ⚪ Pending |\n");
        md.flush();
        std::cout.rdbuf(previous);
        const auto clean = std::regex_replace(output.str(), std::regex("\033\\[[0-?]*[ -/]*[@-~]"), "");
        require(clean.find("R1    🟡 Started") != std::string::npos && clean.find("R2    🟢 Done") != std::string::npos &&
                    clean.find("R3    ⚪ Pending") != std::string::npos,
                "emoji table rows align consistently");
        std::ostringstream short_delim;
        previous = std::cout.rdbuf(short_delim.rdbuf());
        tui::StreamMarkdown md2("", false);
        md2.feed("| # | Emoji | Title |\n| :--: | :--: | :--- |\n| 1 | 🐞 | Bug |\n");
        md2.flush();
        std::cout.rdbuf(previous);
        const auto clean2 = std::regex_replace(short_delim.str(), std::regex("\033\\[[0-?]*[ -/]*[@-~]"), "");
        require(clean2.find("| :--:") == std::string::npos && clean2.find("🐞") != std::string::npos,
                "short GFM alignment delimiters like :--: render as tables");
    }
    {
        // Issue #9: command messages are skipped and recent_messages_start counts conversation turns.
        const json history = json::array({
            {{"role", "user"}, {"content", "u1"}},
            {{"role", "assistant"}, {"content", "a1"}},
            {{"role", "user"}, {"content", "u2"}},
            {{"role", "assistant"}, {"content", "a2"}},
            {{"role", "user"}, {"content", "u3"}},
            {{"role", "tool_use"}, {"id", "t1"}, {"name", "bash"}, {"args", {{"cmd", "ls"}}}},
            {{"role", "tool_result"}, {"id", "t1"}, {"name", "bash"}, {"result", {{"exit_code", 0}}}},
            {{"role", "assistant"}, {"content", "a3"}},
            {{"role", "user"}, {"content", "/usage"}, {"command_input", true}},
            {{"role", "command"}, {"command", "usage"}, {"content", "Usage snapshot"}},
        });
        const std::size_t start = tui::recent_messages_start(history, 5);
        require(start == 1, "recent_messages_start walks back 5 user/assistant messages ignoring commands and tools");
        std::ostringstream output;
        auto* previous = std::cout.rdbuf(output.rdbuf());
        tui::render_message_slice(history, start, history.size());
        std::cout.rdbuf(previous);
        const auto clean = std::regex_replace(output.str(), std::regex("\033\\[[0-?]*[ -/]*[@-~]"), "");
        require(clean.find("Usage snapshot") == std::string::npos && clean.find("/usage") == std::string::npos,
                "command entries and command_input prompts are omitted from resume recap");
        require(clean.find("a1") != std::string::npos && clean.find("a3") != std::string::npos,
                "resume recap includes the last 5 user/assistant messages");
    }
    std::cout << "PASS: clean tool transcript rendering\n";
    return 0;
}
