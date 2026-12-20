#pragma once
#include <string>
#include <vector>

namespace tui {

// Streaming markdown renderer.
// Feed chunks as they arrive; the renderer emits formatted ANSI output
// to stdout progressively. Call flush() at end of response.
class StreamMarkdown {
public:
    StreamMarkdown() = default;
    explicit StreamMarkdown(std::string ambient_style, bool rewrite_spans = true);
    void feed(const std::string& chunk);
    void flush();

private:
    enum class State {
        Normal,
        ListMarker, // bounded lookahead for list numbers or bullets
        Star1,      // saw '*'
        Italic,     // inside *...*
        Bold,       // inside **...**
        BoldClose,  // inside bold, saw one closing '*'
        InlineCode, // inside `...`
        Backtick1,  // saw '`' — fence or inline code
        Backtick2,  // saw '``'
        FenceInfo,  // reading language after ```
        CodeBlock,  // inside ``` ... ```
        Header,     // counting '#' at line start
        InHeader,   // reading header text
        LinkLabel,  // inside [...]
        LinkMid,    // saw ']' after [...], checking for '('
        LinkUrl,    // inside [...](...)
    };

    State state = State::Normal;
    bool at_line_start = true;
    std::string list_marker;
    bool star_at_line_start = false;
    bool in_quote_line = false;
    bool skip_quote_space = false;
    std::string ambient_style;

    // Inline span rewrite tracking
    bool rewrite_spans = true; // completed messages emit spans once, without terminal rewinds
    std::string span_marker;
    std::string span_buf; // content printed so far in the span
    int open_len = 0;     // visible chars of the opening marker
    int span_cols = 0;    // visible content chars printed (for rewind)

    // Inline links
    std::string link_label;
    std::string link_url;
    State link_return_state = State::Normal;

    // Header
    int header_level = 0;
    bool header_inline_code = false;

    // Code block
    bool in_code_block = false;
    std::string code_line;
    bool code_line_started = false;
    std::string lang;
    int line_num = 1;
    bool pending_blank = false;
    bool compact_heading_gap = false;
    bool bold_heading = false;
    bool heading_closed = false;
    int prose_newlines = 0;

    // Only pipe-led table candidates are buffered; ordinary prose stays streaming.
    std::string table_line;
    std::string table_header;
    std::vector<std::vector<std::string>> table_rows;
    std::vector<int> table_align; // 0 inferred, 1 left, 2 right, 3 center
    size_t table_bytes = 0;
    bool table_active = false;
    bool table_emitted = false;

    void feed_char(char c);
    void finish_table_line();
    void emit_table();
    void replay_table_candidate();
    void process(char c);

    // Print the opening marker in dim, start tracking
    void begin_span(const std::string& marker);

    // Erase span from screen and reprint with ANSI formatting
    void commit_span(const std::string& ansi_open, const std::string& ansi_close);

    // Abandon span: leave what's on screen, reset tracking
    void abandon_span();

    std::string line_style() const;

    void emit_code_line();
    void emit_pending_blank();
};

} // namespace tui
