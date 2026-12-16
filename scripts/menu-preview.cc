// Standalone interactive TUI menu gallery. Compiles the real selector
// renderer and palette directly so styles, truncation, spinners, and key
// decoding match the live TUI without requiring a running daemon.
#include "../src/tui/selector.cc"
#include "tui/fields.hpp"
#include "tui/prompt_marker.hpp"

#include <chrono>

namespace {
using namespace tui;
using Line = std::vector<StyledTextSegment>;
using Strings = std::vector<std::string>;

const Strings menus = {
    "Sessions  /chats",        "Models  /models",     "Global config  /config", "Connections  /connect",
    "Effort  /effort",         "Security  /security", "Skills  /skills",        "MCP servers  /mcps",
    "Provider sign-in  /auth", "Tool approval",       "Cloud sign-in",          "Continue  --continue",
    "Terminals  /terminals",   "Agents  /agents",     "Commands  /help",        "Prompt colors",
    "Context  /context",       "Usage  /usage",       "Hooks  /hooks",          "Live turn & queue",
    "New chat  /new",          "No runtime  --client",
};
const std::string shortcuts = "1234567890abcdefghijkl";
const Strings runtimes = {"Local", "Cloud", "Production"};
const Strings efforts = {"Low", "Medium", "High", "XHigh", "Max"};
const Strings effort_help = {
    "Fastest replies with minimal thinking — best for quick edits and simple questions.",
    "Balanced speed and reasoning quality for most tasks.",
    "Deeper step-by-step reasoning for complex refactors and debugging.",
    "Extended reasoning depth for hard architectural and multi-file problems.",
    "Maximum reasoning budget for the toughest open-ended investigations.",
};
const Strings settings = {"Auto-compact", "Hooks",         "Token budget", "Scroll chat on turn end", "Full conversation screen",
                          "Security",     "Hide thinking", "Subagents"};
const Strings config_help = {
    "Token limit where auto-compact triggers. Auto-compact summarizes older messages to keep context lean and responses fast.",
    "Allow configured hooks (file watchers, webhooks, cron, Telegram) to trigger turns automatically.",
    "Cap total tokens spent per turn or job. Use Left and Right to adjust the budget.",
    "Automatically jump to the bottom of the transcript when a response finishes.",
    "Keep the conversation in a dedicated full-screen scrollable view instead of normal terminal scrollback.",
    "Default permission mode for this runtime. Full access skips approvals and allows writes outside the workspace.",
    "Hide reasoning tokens for models that stream their thinking, while keeping answers and tool results visible.",
    "Allow the agent to delegate independent tasks to parallel subagents so long investigations stay out of the main chat.",
};
const Strings skill_names = {"Code review", "Documentation", "Release checklist", "Browser tests", "Data analysis"};
const Strings skill_help = {
    "Audits diffs for correctness, regressions, edge cases, and missing test coverage before merging.",
    "Updates READMEs, API references, and architecture notes to match code changes.",
    "Verifies version bumps, changelog entries, staging checks, and rollback readiness before a release.",
    "Runs headless browser flows to verify UI interactions, routing, and visual regressions.",
    "Inspects CSV/JSON datasets, computes summary statistics, and generates concise reports.",
};
const Strings mcp_names = {"GitHub", "Linear", "Documentation", "Browser"};
const Strings mcp_help = {
    "Accesses pull requests, issues, diffs, and CI status on GitHub via MCP.",
    "Reads and updates Linear issues, cycles, and project status.",
    "Searches indexed internal docs and API specs.",
    "Drives a real browser tab for live inspection and DOM queries.",
};
const Strings agent_names = {"Default", "Reviewer", "Researcher", "Writer"};
const Strings agent_help = {
    "General-purpose coding assistant using your runtime's default model, effort, and permissions.",
    "Read-only code reviewer focused on bugs, security issues, and test gaps without modifying files.",
    "Deep codebase and web researcher optimized for long investigations and structured summaries.",
    "Concise technical writer for docs, release notes, and user-facing copy.",
};
const Strings command_names = {
    "/chats",  "/models",   "/config",   "/connect", "/effort", "/security", "/skills", "/mcps",   "/auth", "/agents",
    "/hooks",  "/terminal", "/context",  "/usage",   "/rules",  "/new",      "/fork",   "/cwd",    "/compact", "/exit",
};
const Strings command_desc = {
    "Search and switch chats across connected runtimes",
    "Pick a model and reasoning effort for this chat or runtime",
    "Configure runtime defaults (auto-compact, hooks, security, subagents)",
    "Connect, switch, or disconnect Local, Cloud, SSH, and HTTPS runtimes",
    "Adjust reasoning effort for the current chat or runtime default",
    "Set permission mode: default, sandbox, or full access",
    "Choose which skills are exposed to the current chat",
    "Enable or disable MCP servers for the current chat",
    "Sign in to providers (ChatGPT, Claude Code, Antigravity, API keys)",
    "Switch the active agent profile for this chat",
    "Inspect, pause, or resume automated hooks",
    "List, inspect, or close running background terminals",
    "Show context window usage, active rules, and loaded tools",
    "Show token and cost usage for today and this month",
    "Show project rules currently active in this workspace",
    "Start a fresh chat on the active runtime",
    "Fork the current conversation into a new chat",
    "View or change the working directory for this chat",
    "Compact older messages to free context space",
    "Exit the Nubols TUI",
};
const Strings models = {"GPT-6-Luna", "Sonnet 5.5", "Opus 5.5",      "Gemini 4 Neon", "GPT-6", "GPT-6 Mini", "Haiku", "Gemini Flash",
                        "Qwen Coder", "DeepSeek",   "Mistral Large", "Llama",         "Gemma", "Codestral",  "Kimi"};
const Strings providers = {"OpenAI", "Anthropic",  "Anthropic", "Antigravity", "OpenAI", "OpenAI",  "Anthropic", "Google",
                           "Ollama", "OpenRouter", "Mistral",   "Ollama",      "Ollama", "Mistral", "OpenRouter"};

std::string unix_spinner(long long ms) {
    static const char* kFrames[] = {"|", "/", "-", "\\"};
    return kFrames[(ms / 150) % 4];
}

std::string pad_right(const std::string& text, size_t width) {
    const int w = visual_width(text);
    return w < int(width) ? std::string(width - size_t(w), ' ') : "  ";
}

Strings wrap_footer(const std::string& text, int cols) {
    Strings out;
    std::istringstream words(text);
    std::string word, line;
    while (words >> word) {
        if (!line.empty() && visual_width(line + " " + word) > std::max(10, cols - 2)) {
            out.push_back("  " + line);
            line.clear();
        }
        if (!line.empty())
            line += ' ';
        line += word;
    }
    if (!line.empty())
        out.push_back("  " + line);
    return out;
}

Strings chats(int runtime, bool project, bool saved) {
    Strings titles = {"Running a Command That Hangs for 100 Seconds",
                      "Identifying Who This Is",
                      "Identifying the Assistant",
                      "Asking who this is 2",
                      "Identify which model is running",
                      "Asking who the assistant is",
                      "Short poem request",
                      "Free up SSD space by moving files to HDD",
                      "Fix ignored model settings",
                      "Changing terminal style options",
                      "Create desktop shortcut",
                      "List files with ls command",
                      "Test",
                      "Write a 300-word essay",
                      "Introduction and asking who this is",
                      "How to change the model",
                      "Review the login flow",
                      "Compare two branches",
                      "Project setup",
                      "Fix the build",
                      "Check the release notes",
                      "Review documentation"};
    if (runtime == 1)
        titles = {"Build the landing page", "Review billing",    "Research competitors", "Summarize customer interviews",
                  "Short poem request",     "Fix the dashboard", "Check workspace usage"};
    if (runtime == 2)
        titles = {"Inspect service logs", "Check available disk space", "Review deployment", "Short poem request"};
    if (project)
        titles.resize(titles.size() / 2);
    if (!saved && runtime == 0)
        titles.insert(titles.begin(), "New chat");
    return titles;
}

int cycle(int index, int delta, int count) {
    return (index + delta + count) % count;
}

struct Gallery {
    char menu = 0;
    int selected = 0, begin = 0, rt = 0, active = 0, security = 2, compact = 250, budget = 100;
    int default_model = 0, default_effort = 1, current_model = 0, current_effort = 1;
    int effort_cursor = 1;
    int selected_agent = 0;
    int selected_security = 0;
    int new_chat_rt = -1;
    std::string new_chat_dir;
    std::vector<int> effort = std::vector<int>(models.size(), 1);
    bool project = false, running = true, hooks = true, auth_confirm = false, add_conn = false;
    bool connected[4] = {true, true, true, false};
    bool enabled[8] = {true, true, false, false, false, false, false, false};
    bool auth_connected[7] = {true, true, true, false, true, false, true};
    bool hook_enabled[4] = {true, true, false, true};
    std::string queries[3], note, hints;
    std::vector<int> matches;
    std::vector<LiveSelectRow> rows;
    std::vector<Line> lines;
    int cols = 0, height = 0;
    std::chrono::steady_clock::time_point started = std::chrono::steady_clock::now();

    long long elapsed_ms() const {
        return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - started).count();
    }
    bool animated() const {
        return menu == '1' || menu == 'a' || menu == 'c' || menu == 'j';
    }
    bool sessions() const {
        return menu == '1' || menu == 'b';
    }
    bool searchable() const {
        return sessions() || menu == '2';
    }
    bool paginated_list() const {
        return searchable() || menu == 'e' || menu == 0;
    }
    std::string& query() {
        return queries[sessions() ? rt : 0];
    }
    void reset() {
        selected = begin = 0;
        note.clear();
    }
    void title(const std::string& text) {
        lines.push_back({{text, c(kGray)}});
    }
    void add(const Strings& names) {
        for (const auto& name : names) {
            LiveSelectRow row;
            row.title = name;
            rows.push_back(row);
        }
    }
    void scope(const std::string& name) {
        lines.push_back({{name + " · ", c(kGray)}, {runtimes[active], c(kWhite)}});
    }
    void assemble() {
        rows.clear();
        lines.clear();
        hints.clear();
        const long long ms = elapsed_ms();
        const std::string spin = unix_spinner(ms);
        const std::string dots((ms / 600) % 3 + 1, '.');
        switch (menu) {
        case 0:
            lines.push_back({{"Nubols", c(kHeading), true}, {"  Menu preview", c(kWhite)}, {"  ·  Mock data only", c(kGray)}});
            hints = "Shortcut or ↑/↓ + Enter open · Q quit";
            add(menus);
            for (size_t i = 0; i < rows.size(); ++i)
                rows[i].prefix = shortcuts.substr(i, 1) + "  ";
            break;
        case '1':
        case 'b': {
            const bool saved = menu == 'b';
            const Strings paths = {"~/nubols-agent", "/workspace", "/srv/app"};
            lines.push_back({{saved ? "Continue " : "Sessions ", c(kGray)},
                             {project ? paths[rt] : "All chats", c(kWhite)},
                             {" · Runtime ", c(kGray)},
                             {runtimes[rt], c(kWhite)},
                             {" (" + std::to_string(rt + 1) + "/" + std::to_string(runtimes.size()) + ")", c(kGray)}});
            hints = "←/→ runtime · Enter open · Ctrl+Q scope · Ctrl+X stop · Ctrl+S hooks · Esc to exit";
            add(chats(rt, project, saved));
            for (auto& row : rows) {
                row.chip = "[Agent: Default]";
                if (row.title == "New chat") {
                    row.suffix = "  (unsaved)  (active)";
                    row.bold = true;
                }
                if (row.title == "Running a Command That Hangs for 100 Seconds" && running) {
                    row.status = spin + " Working" + dots;
                    row.status_color = c(kBlue);
                }
                if (row.title == "Review billing")
                    row.marker = hooks ? "●" : "⚬";
            }
            break;
        }
        case '2':
            scope("Models");
            hints = "←/→ effort · Enter select · Ctrl+D set default · Esc to exit";
            lines.push_back(
                {{"Default ", c(kGray)}, {models[default_model], c(kWhite)}, {" · ", c(kGray)}, {efforts[default_effort], c(kWhite)}});
            add(models);
            for (size_t i = 0; i < rows.size(); ++i) {
                auto& row = rows[i];
                row.suffix = pad_right(row.title, 18) + providers[i];
                row.chip = efforts[effort[i]];
                if (int(i) == current_model && effort[i] == current_effort) {
                    row.status = "[Current]";
                    row.status_color = c(kWarn);
                }
            }
            break;
        case '3':
            scope("Global config");
            hints = "Enter toggle · ←/→ adjust · Esc to exit";
            add(settings);
            for (int i = 0; i < 8; i++) {
                auto& row = rows[i];
                row.prefix = i == 5 ? "    " : enabled[i] ? "[×] " : "[ ] ";
                if (i == 5)
                    row.status = "< " + Strings{"default", "sandbox", "full"}[security] + " >";
                if (enabled[i] && (i == 0 || i == 2))
                    row.status = "< " + std::to_string(i == 0 ? compact : budget) + "k tokens >";
                row.status_color = c(i == selected ? kWhite : kGray);
            }
            break;
        case '4': {
            if (add_conn) {
                title("Add connection");
                hints = "Enter select · Esc back";
                add({"Nubols Cloud", "SSH", "HTTPS"});
                rows[0].suffix = "  Sign in with a browser device code";
                rows[1].suffix = "           Connect to user@server over SSH";
                rows[2].suffix = "         Connect to https://host with a runtime token";
                break;
            }
            title("Connections");
            hints = "Enter select · Ctrl+D toggle connection · Esc to exit";
            const Strings names = {"Local", "Nubols Cloud", "Production", "Development", "+ Add connection"};
            add(names);
            for (int i = 0; i < 4; i++) {
                rows[i].suffix = pad_right(rows[i].title, 20);
                rows[i].status = i == active ? "Current" : connected[i] ? "Connected" : "Offline";
                rows[i].status_color = c(i == active ? kWarn : connected[i] ? kSuccess : kGray);
            }
            break;
        }
        case '5': {
            scope("Effort");
            hints = "←/→ adjust · Enter select · Ctrl+D set default · Esc to exit";
            title("");
            // Compute label positions dynamically so ▲ lands dead-center over each label.
            constexpr int kGap = 5;
            std::vector<int> centers;
            int total_w = 0;
            for (size_t i = 0; i < efforts.size(); ++i) {
                if (i > 0)
                    total_w += kGap;
                const int w = visual_width(efforts[i]);
                centers.push_back(total_w + w / 2);
                total_w += w;
            }
            const int pointer = centers[size_t(effort_cursor)];
            const int header_gap = std::max(1, total_w - 6 - 7); // "Faster" (6) .. "Smarter" (7)
            lines.push_back({{"     Faster" + std::string(size_t(header_gap), ' ') + "Smarter", c(kGray)}});

            std::string left_track, right_track;
            for (int i = 0; i < pointer; ++i)
                left_track += "─";
            for (int i = pointer + 1; i < total_w; ++i)
                right_track += "─";
            lines.push_back({{"  ", ""},
                             {"◂  ", c(effort_cursor > 0 ? kWhite : kGray)},
                             {left_track, c(kBlue)},
                             {"▲", c(kHeading), true},
                             {right_track, c(kGray)},
                             {"  ▸", c(effort_cursor < int(efforts.size()) - 1 ? kWhite : kGray)}});

            Line labels;
            labels.push_back({"     ", ""});
            for (size_t i = 0; i < efforts.size(); ++i) {
                if (i > 0)
                    labels.push_back({std::string(size_t(kGap), ' '), ""});
                const bool active_level = int(i) == effort_cursor;
                labels.push_back({efforts[i], c(active_level ? kWhite : kGray), active_level});
            }
            lines.push_back(std::move(labels));
            title("");
            Line desc;
            desc.push_back({"  " + effort_help[effort_cursor], c(kLightGray)});
            if (effort_cursor == current_effort)
                desc.push_back({"  (current)", c(kWarn)});
            if (effort_cursor == default_effort)
                desc.push_back({"  (default)", c(kGray)});
            lines.push_back(std::move(desc));
            break;
        }
        case '6':
            title("Security");
            hints = "Enter select · Esc to exit";
            add({"Default", "Sandbox", "Full access"});
            rows[0].suffix = pad_right(rows[0].title, 14) + "agent permissions, unrestricted filesystem";
            rows[1].suffix = pad_right(rows[1].title, 14) + "agent permissions, writes limited to workspace";
            rows[2].suffix = pad_right(rows[2].title, 14) + "no approvals, unrestricted filesystem";
            rows[selected_security].status = "[Current]";
            rows[selected_security].status_color = c(kWarn);
            break;
        case '7':
        case '8':
            scope(menu == '7' ? "Skills" : "MCP servers");
            hints = "Enter toggle · Esc to exit";
            add(menu == '7' ? skill_names : mcp_names);
            for (size_t i = 0; i < rows.size(); i++)
                rows[i].prefix = enabled[i] ? "[×] " : "[ ] ";
            break;
        case '9': {
            scope("Provider sign-in");
            if (auth_confirm) {
                title("Sign in again?");
                hints = "Enter confirm · Esc to exit";
                add({"No, keep the current sign-in", "Yes, sign in again"});
            } else {
                hints = "Enter sign in · Esc to exit";
                const Strings auth_names = {"ChatGPT (Codex)", "Claude Code", "Antigravity", "OpenCode Go",
                                            "OpenRouter",      "Firecrawl",   "Ollama"};
                add(auth_names);
                for (size_t i = 0; i < rows.size(); ++i) {
                    rows[i].suffix = pad_right(rows[i].title, 20);
                    rows[i].status = auth_connected[i] ? "Connected" : "Signed out";
                    rows[i].status_color = c(auth_connected[i] ? kSuccess : kGray);
                }
            }
            break;
        }
        case '0':
            lines.push_back({{"Allow Bash?", c(kPermission), true}, {"  npm test", c(kWhite)}});
            hints = "Enter select · 1–3 choose · Esc cancel";
            add({"Yes", "Yes, and auto-accept for this turn", "No, give instructions"});
            for (size_t i = 0; i < rows.size(); i++)
                rows[i].prefix = std::to_string(i + 1) + " ";
            break;
        case 'a': {
            lines.push_back(
                {{"Open ", c(kGray)}, {"https://nubols.com/app#connect", c(kWhite)}, {" in your browser and sign in.", c(kGray)}});
            lines.push_back({{"Enter code ", c(kGray)}, {"DEMO-ONLY", c(kHeading), true}});
            title("");
            const std::string padded_dots = dots + std::string(3 - dots.size(), ' ');
            lines.push_back({{"  " + spin + " Waiting for approval" + padded_dots, c(kBlue)}});
            hints = "Enter simulate approval · Esc cancel";
            break;
        }
        case 'c': {
            scope("Terminals");
            hints = "Enter attach · Ctrl+X stop · Esc to exit";
            const long long secs = 12 + (ms / 1000);
            add({"build", "server", "tests", "lint"});
            rows[0].suffix = pad_right(rows[0].title, 10) + "make -j4 nubols";
            rows[0].status = spin + " Running " + format_duration(secs);
            rows[0].status_color = c(kBlue);
            rows[1].suffix = pad_right(rows[1].title, 10) + "shell (interactive)";
            rows[1].status = spin + " Running " + format_duration(secs + 47);
            rows[1].status_color = c(kBlue);
            rows[2].suffix = pad_right(rows[2].title, 10) + "bun test";
            rows[2].status = "Exit 0";
            rows[2].status_color = c(kSuccess);
            rows[3].suffix = pad_right(rows[3].title, 10) + "make format-check";
            rows[3].status = "Exit 1";
            rows[3].status_color = c(kOff);
            break;
        }
        case 'd':
            scope("Agents");
            hints = "Enter select · Esc to exit";
            add(agent_names);
            rows[selected_agent].status = "[Current]";
            rows[selected_agent].status_color = c(kWarn);
            break;
        case 'e':
            title("Commands");
            hints = "Enter run · Esc to exit";
            add(command_names);
            for (size_t i = 0; i < rows.size(); ++i)
                rows[i].suffix = pad_right(rows[i].title, 12) + command_desc[i];
            break;
        case 'f': {
            title("Prompt colors");
            hints = "Security mode is shown by > color only";
            title("");
            const Strings modes = {"default", "sandbox", "full"};
            const Strings prefixes = {"~", "Cloud ~", "production /srv/app"};
            const Strings agents = {"", "Reviewer", ""};
            for (size_t i = 0; i < modes.size(); ++i) {
                set_prompt_mode(modes[i]);
                Line hdr;
                const auto space = prefixes[i].find(' ');
                if (space != std::string::npos) {
                    hdr.push_back({prefixes[i].substr(0, space + 1), c(kBlue)});
                    hdr.push_back({prefixes[i].substr(space + 1), c(kGray)});
                } else {
                    hdr.push_back({prefixes[i], c(kBlue)});
                }
                if (!agents[i].empty()) {
                    hdr.push_back({" · ", c(kGray)});
                    hdr.push_back({agents[i], c(kLightGray)});
                }
                hdr.push_back({" · GPT-6-Luna · Medium", c(kGray)});
                lines.push_back(std::move(hdr));
                lines.push_back({{"> ", c(prompt_color())}, {"Write a short poem", c(kUser)}, {"   (" + modes[i] + ")", c(kGray)}});
                title("");
            }
            set_prompt_mode("default");
            break;
        }
        case 'g': {
            scope("Context");
            title("");
            lines.push_back({{"  Context   ", c(kGray)},
                             {"42,800 / 250,000 tokens", c(kWhite)},
                             {" · ", c(kGray)},
                             {"17%", c(kGray)}});
            Line bar;
            bar.push_back({"            ", ""});
            constexpr int kBarWidth = 30;
            constexpr int kFilled = 5;
            constexpr int kMarker = 24; // ~80% auto-compact threshold
            for (int i = 0; i < kBarWidth; ++i) {
                const std::string bg = i < kFilled ? c(kContextFill) : c(kEmptyFill);
                if (i == kMarker)
                    bar.push_back({"│", bg + c(kCompactMarker)});
                else
                    bar.push_back({i < kFilled ? "░" : " ", bg});
            }
            lines.push_back(std::move(bar));
            lines.push_back({{"            Auto-compact at ", c(kGray)},
                             {"200,000 tokens", c(kCompactMarker)},
                             {" · ~80%", c(kGray)}});
            title("");
            lines.push_back({{"  Model     ", c(kGray)}, {"GPT-6-Luna", c(kWhite)}, {" · ", c(kGray)}, {"OpenAI", c(kWhite)}});
            lines.push_back({{"  Effort    ", c(kGray)}, {"Medium", c(kWhite)}});
            lines.push_back({{"  Session   ", c(kGray)},
                             {"18 messages", c(kWhite)},
                             {" · ", c(kGray)},
                             {"18 in context", c(kWhite)},
                             {" · ", c(kGray)},
                             {"14 tools", c(kWhite)}});
            lines.push_back({{"  Memory    ", c(kGray)}, {"Auto-compact ", c(kWhite)}, {"ON", c(kSuccess)}});
            lines.push_back({{"  Rules     ", c(kGray)}, {"AGENTS.md", c(kWhite)}});
            hints = "Esc to exit";
            break;
        }
        case 'h': {
            lines.push_back({{"Usage · ", c(kGray)},
                             {runtimes[rt], c(kWhite)},
                             {" (" + std::to_string(rt + 1) + "/" + std::to_string(runtimes.size()) + ")", c(kGray)}});
            title("Measured tokens · last 7 days · all sessions");
            title("");
            struct DayBar {
                const char* date;
                int bars;
                const char* count;
            };
            struct RuntimeUsage {
                const char* total;
                const char* in_tok;
                const char* out_tok;
                const char* cached;
                const char* cache_pct;
                const char* estimate;
                const char* requests;
                DayBar week[7];
            };
            const RuntimeUsage per_rt[3] = {
                {"1,842,600 tokens", "1,610,200 in", "232,400 out", "1,124,000 tokens", "70% of input", "$4.82 USD", "142 requests",
                 {{"Dec 07", 8, "164,200"}, {"Dec 08", 14, "285,900"}, {"Dec 09", 6, "118,400"}, {"Dec 10", 20, "412,800"},
                  {"Dec 11", 11, "221,500"}, {"Dec 12", 24, "455,600"}, {"Dec 13", 10, "184,200"}}},
                {"3,418,900 tokens", "3,012,400 in", "406,500 out", "2,410,000 tokens", "80% of input", "$9.14 USD", "268 requests",
                 {{"Dec 07", 18, "512,000"}, {"Dec 08", 22, "624,300"}, {"Dec 09", 15, "418,200"}, {"Dec 10", 24, "689,100"},
                  {"Dec 11", 12, "340,800"}, {"Dec 12", 19, "522,400"}, {"Dec 13", 11, "312,100"}}},
                {"612,400 tokens", "541,900 in", "70,500 out", "318,200 tokens", "59% of input", "$1.65 USD", "49 requests",
                 {{"Dec 07", 4, "48,200"}, {"Dec 08", 9, "102,400"}, {"Dec 09", 3, "34,100"}, {"Dec 10", 14, "162,800"},
                  {"Dec 11", 6, "68,900"}, {"Dec 12", 10, "118,500"}, {"Dec 13", 7, "77,500"}}},
            };
            const auto& u = per_rt[rt % 3];
            lines.push_back({{"  Measured  ", c(kGray)},
                             {u.total, c(kWhite)},
                             {" · ", c(kGray)},
                             {u.in_tok, c(kWhite)},
                             {" · ", c(kGray)},
                             {u.out_tok, c(kWhite)}});
            lines.push_back({{"  Cached    ", c(kGray)}, {u.cached, c(kWhite)}, {" · ", c(kGray)}, {u.cache_pct, c(kSuccess)}});
            lines.push_back({{"  Estimate  ", c(kGray)}, {u.estimate, c(kWhite)}, {" · ", c(kGray)}, {u.requests, c(kWhite)}});
            title("");
            for (const auto& d : u.week) {
                std::string bar;
                for (int i = 0; i < d.bars; ++i)
                    bar += "━";
                lines.push_back({{"  " + std::string(d.date) + "  ", c(kGray)},
                                 {bar, c(kBlue)},
                                 {std::string(size_t(24 - d.bars + 2), ' '), ""},
                                 {d.count, c(kWhite)}});
            }
            hints = "←/→ runtime · Esc to exit";
            break;
        }
        case 'i':
            scope("Hooks");
            hints = "Enter toggle · Esc to exit";
            add({"file-watch:build", "webhook:github-pr", "cron:nightly-audit", "telegram:alerts"});
            for (size_t i = 0; i < rows.size(); ++i) {
                rows[i].prefix = hook_enabled[i] ? "[×] " : "[ ] ";
                rows[i].suffix = pad_right(rows[i].title, 22);
                rows[i].status = hook_enabled[i] ? "Listening" : "Paused";
                rows[i].status_color = c(hook_enabled[i] ? kCyan : kGray);
            }
            break;
        case 'j': {
            title("Live turn, tool status & queued messages/hooks");
            title("");
            const long long secs = 4 + (ms / 1000);
            lines.push_back({{"  [tool] ", c(kBlue)},
                             {"bash(make -j4 nubols)", c(kWhite)},
                             {" · ", c(kGray)},
                             {spin + " Running " + format_duration(secs), c(kBlue)}});
            lines.push_back({{"    g++ -std=c++17 -O2 -c src/tui/responsive_turn.cc", c(kGray)}});
            lines.push_back({{"  [tool] ", c(kBlue)}, {"bash(git status -s)", c(kWhite)}, {" · ", c(kGray)}, {"Exit 0", c(kSuccess)}});
            lines.push_back({{"  [tool] ", c(kBlue)}, {"bash(make test)", c(kWhite)}, {" · ", c(kGray)}, {"Exit 1", c(kOff)}});
            title("");
            lines.push_back({{"  " + spin + " Thinking" + dots, c(kBlue)}});
            title("");
            lines.push_back({{"  [Ctrl + S] to steer · [Ctrl + Y] to unqueue", c(kGray)}});
            lines.push_back({{"    1 ", c(kGray)}, {"refactor the ACP permission prompt", c(kLightGray)}});
            lines.push_back({{"    2 ", c(kGray)}, {"[hook]", c(kCyan)}, {" on-build-done", c(kLightGray)}});
            title("");
            lines.push_back({{"  Cloud ", c(kBlue)},
                             {"/home/nebula/workspace/tui-test", c(kGray)},
                             {" · ", c(kGray)},
                             {"Reviewer", c(kLightGray)},
                             {" · Gemini 4 Neon · Medium", c(kGray)}});
            lines.push_back({{"  > ", c(kPrompt)}, {"check if any tests failed after the merge", c(kUser)}});
            break;
        }
        case 'k': {
            if (new_chat_rt < 0) {
                lines.push_back({{"New chat · ", c(kGray)}, {"Select runtime", c(kWhite)}});
                hints = "Enter select · Esc cancel";
                add(runtimes);
                for (size_t i = 0; i < rows.size(); ++i) {
                    rows[i].suffix = pad_right(rows[i].title, 18);
                    rows[i].status = int(i) == active ? "Current" : "Connected";
                    rows[i].status_color = c(int(i) == active ? kWarn : kSuccess);
                }
            } else {
                lines.push_back({{"New chat · ", c(kGray)}, {runtimes[new_chat_rt], c(kWhite)}});
                lines.push_back({{"Directory (Enter to confirm): ", c(kGray)}, {new_chat_dir + "▏", c(kWhite)}});
                hints = "Edit path · Enter confirm · Esc back";
            }
            break;
        }
        case 'l': {
            title("No runtime connected");
            hints = "Enter select · Esc quit";
            add({"Start Local runtime", "Connect to Nubols Cloud", "Connect via SSH", "Connect via HTTPS", "production"});
            rows[0].suffix = pad_right(rows[0].title, 26) + "Run Nubols on this computer";
            rows[1].suffix = pad_right(rows[1].title, 26) + "Sign in with a browser device code";
            rows[2].suffix = pad_right(rows[2].title, 26) + "user@server over SSH";
            rows[3].suffix = pad_right(rows[3].title, 26) + "https://host with a runtime token";
            rows[4].suffix = pad_right(rows[4].title, 26) + "ops@prod.example.com  /srv/app";
            break;
        }
        }
        matches = filter_rows(rows, query());
        if (searchable())
            title("Search: " + (query().empty() ? "type to filter" : query() + "▏") + "  (" + std::to_string(matches.size()) + "/" +
                  std::to_string(rows.size()) + ")");
    }
    void draw() {
        cols = std::max(1, terminal_cols() - 1);
        height = std::max(1, terminal_rows() - 1);
        assemble();
        const int count = static_cast<int>(matches.size());
        selected = std::clamp(selected, 0, std::max(0, count - 1));
        Strings footer;
        if (menu == '3' && count > 0) {
            const int idx = matches[selected];
            std::string desc;
            switch (idx) {
            case 0:
                desc = enabled[0]
                           ? "Auto-compact triggers at " + std::to_string(compact) +
                                 "k tokens, summarizing older messages to keep context lean and responses fast. Use ←/→ to adjust."
                           : "Off. Enable to summarize older messages automatically when the conversation gets long.";
                break;
            case 1:
                desc = enabled[1]
                           ? "Active. Configured hooks (file watchers, webhooks, cron, Telegram) can trigger turns automatically."
                           : "Paused. Configured hooks will not trigger turns until re-enabled.";
                break;
            case 2:
                desc = enabled[2]
                           ? "Caps total tokens spent per turn or job at " + std::to_string(budget) + "k tokens. Use ←/→ to adjust."
                           : "Off. Enable to set a maximum token cap per turn or job.";
                break;
            case 3:
                desc = enabled[3] ? "Automatically jumps to the bottom of the transcript when a response finishes."
                                  : "Keeps your current scroll position when a response finishes.";
                break;
            case 4:
                desc = enabled[4] ? "Uses a dedicated full-screen scrollable view instead of normal terminal scrollback."
                                  : "Uses normal terminal scrollback for the conversation.";
                break;
            case 5:
                desc = security == 0
                           ? "Default permission mode for this runtime. Asks before edits and commands, with unrestricted filesystem access."
                           : security == 1
                                 ? "Sandbox mode for this runtime. Asks before edits and commands, and restricts writes to the workspace."
                                 : "Full access skips approvals and allows writes outside the workspace.";
                break;
            case 6:
                desc = enabled[6] ? "Hides reasoning tokens for models that stream them, keeping replies and tool results visible."
                                  : "Shows reasoning tokens for models that stream them.";
                break;
            case 7:
                desc = enabled[7]
                           ? "Lets the agent delegate independent tasks to parallel subagents so long investigations stay out of the main chat."
                           : "Off. The agent handles all work in the main conversation without spawning subagents.";
                break;
            }
            footer = wrap_footer(desc, cols);
        } else if (menu == '7' && count > 0)
            footer = wrap_footer(skill_help[matches[selected]], cols);
        else if (menu == '8' && count > 0)
            footer = wrap_footer(mcp_help[matches[selected]], cols);
        else if (menu == 'd' && count > 0)
            footer = wrap_footer(agent_help[matches[selected]], cols);
        if (!note.empty())
            footer.push_back("  " + note);
        const int max_slots = (searchable() || menu == 'e') ? 11 : count;
        const int extra_bottom = (!footer.empty() ? int(footer.size()) + 1 : 0) + (!hints.empty() ? 2 : 0);
        const int reserved = int(lines.size()) + extra_bottom;
        const int available = std::max(1, height - reserved);
        const int slots = std::min({count, max_slots, available});
        // Keep a stable height of `slots` lines and never spend a line on "↑ 1 more"
        // or "↓ 1 more" when that line can show the item itself.
        int end = 0;
        if (count <= slots) {
            begin = 0;
            end = count;
        } else {
            begin = std::clamp(begin, 0, count - 1);
            if (selected < begin)
                begin = selected;
            if (begin == 1)
                begin = 0;
            auto end_for = [&](int b) {
                int cap = slots - (b > 0 ? 1 : 0);
                if (b + cap < count)
                    cap = std::max(1, cap - 1);
                return std::min(count, b + cap);
            };
            end = end_for(begin);
            while (selected >= end && begin + 1 < count) {
                begin = (begin == 0) ? 2 : begin + 1;
                end = end_for(begin);
            }
            if (count - end == 1 && begin > 0) {
                // Show the final item directly instead of "↓ 1 more".
                end = count;
                begin = std::max(0, end - (slots - 1));
                if (begin == 1)
                    begin = 0;
            }
        }
        const bool hidden_above = begin > 0;
        const bool hidden_below = end < count;
        if (hidden_above)
            title("  ↑ " + std::to_string(begin) + " more");
        for (int i = begin; i < end; ++i)
            lines.push_back(live_row_segments(rows[matches[i]], i == selected, cols));
        if (searchable() && count == 0)
            lines.push_back({{"No matches", c(kWhite)}});
        if (hidden_below)
            title("  ↓ " + std::to_string(count - end) + " more");
        if (!footer.empty()) {
            title("");
            for (const auto& line : footer)
                lines.push_back({{line, c(kLightGray)}});
        }
        if (!hints.empty()) {
            title("");
            title("  " + hints);
        }
        std::ostringstream out;
        out << "\033[H";
        for (int i = 0; i < std::min(height, int(lines.size())); i++) {
            out << "\r\033[2K";
            render_styled_line(lines[i], cols, out);
            out << "\r\n";
        }
        std::cout << out.str() << "\033[J" << std::flush;
    }

    void open(char id) {
        const auto saved_started = started;
        *this = Gallery{};
        started = saved_started;
        menu = id;
        project = id == 'b';
        effort_cursor = current_effort;
        if (id == '7' || id == '8')
            enabled[1] = false;
    }

    bool handle(unsigned char ch) {
        const auto key = decode_key(STDIN_FILENO, ch);
        if (key == Key::Cancel)
            return false;
        if (key == Key::Escape || ((ch == 'q' || ch == 'Q') && !(menu == 'k' && new_chat_rt >= 0) && !searchable())) {
            if (menu == 'k' && new_chat_rt >= 0) {
                new_chat_rt = -1;
                new_chat_dir.clear();
                reset();
                return true;
            }
            if (menu == '4' && add_conn) {
                add_conn = false;
                reset();
                return true;
            }
            if (menu == '9' && auth_confirm) {
                auth_confirm = false;
                reset();
                return true;
            }
            if (key == Key::Escape && !query().empty()) {
                query().clear();
                reset();
                return true;
            }
            if (!menu)
                return false;
            const auto last = shortcuts.find(menu);
            open(0);
            selected = static_cast<int>(last);
            return true;
        }
        const int delta = key == Key::Left ? -1 : key == Key::Right ? 1 : 0;
        const int count = static_cast<int>(matches.size());
        note.clear();
        if (menu == '5') {
            if (delta)
                effort_cursor = std::clamp(effort_cursor + delta, 0, int(efforts.size()) - 1);
            if (key == Key::Enter) {
                current_effort = effort_cursor;
                note = "Effort " + efforts[effort_cursor];
            }
            if (ch == 4) {
                default_effort = effort_cursor;
                note = "Default effort " + efforts[effort_cursor] + " · " + runtimes[active];
            }
            return true;
        }
        if ((key == Key::Up || key == Key::Down) && count) {
            selected = cycle(selected, key == Key::Up ? -1 : 1, count);
            return true;
        }
        if (!menu) {
            if (key == Key::Enter)
                open(shortcuts[selected]);
            else if (shortcuts.find(ch) != std::string::npos)
                open(ch);
            return true;
        }
        if ((sessions() || menu == 'h') && delta) {
            rt = cycle(rt, delta, int(runtimes.size()));
            reset();
            return true;
        }
        if (sessions() && ch == 17) {
            project = !project;
            reset();
            return true;
        }
        if (searchable() && (ch == 8 || ch == 127 || ch == 21 || ch >= 32)) {
            auto& text = query();
            if (ch == 21)
                text.clear();
            else if (ch == 8 || ch == 127) {
                if (!text.empty()) {
                    do {
                        text.pop_back();
                    } while (!text.empty() && (static_cast<unsigned char>(text.back()) & 0xc0) == 0x80);
                }
            } else if (text.size() < 256)
                text += char(ch);
            reset();
            return true;
        }
        if (menu == 'a' && key == Key::Enter) {
            menu = '4';
            active = 1;
            selected = 1;
            note = "Cloud connected, Open a new chat on this runtime with /new or switch to a chat with /chats";
            return true;
        }
        if (menu == 'k' && new_chat_rt >= 0) {
            if (key == Key::Enter) {
                const Strings defaults = {"~/nubols-agent", "/home/nebula/workspace", "/srv/app"};
                const std::string dir = new_chat_dir.empty() ? defaults[new_chat_rt] : new_chat_dir;
                active = new_chat_rt;
                note = "Chat new · " + runtimes[new_chat_rt] + " · " + dir;
                new_chat_rt = -1;
                new_chat_dir.clear();
                reset();
            } else if (ch == 8 || ch == 127) {
                if (!new_chat_dir.empty())
                    new_chat_dir.pop_back();
            } else if (ch == 21) {
                new_chat_dir.clear();
            } else if (ch >= 32 && new_chat_dir.size() < 256) {
                new_chat_dir += char(ch);
            }
            return true;
        }
        if (!count)
            return true;
        const auto i = matches[selected];
        if (sessions()) {
            if (ch == 24 && rows[i].title == "Running a Command That Hangs for 100 Seconds")
                running = false;
            if (ch == 19 && rows[i].title == "Review billing")
                hooks = !hooks;
            if (key == Key::Enter)
                note = runtimes[rt] + " · " + rows[i].title;
        } else if (menu == '2') {
            if (delta)
                effort[i] = cycle(effort[i], delta, int(efforts.size()));
            if (ch == 4) {
                default_model = i;
                default_effort = effort[i];
                note = "Default model " + models[i] + " · " + efforts[effort[i]] + " · " + runtimes[active];
            }
            if (key == Key::Enter) {
                current_model = i;
                current_effort = effort[i];
                note = "Model " + models[i] + " · " + efforts[effort[i]];
            }
        } else if (menu == '3') {
            if ((key == Key::Enter || key == Key::Toggle) && i != 5)
                enabled[i] = !enabled[i];
            if (i == 5)
                security = cycle(security, delta, 3);
            if (i == 0 && enabled[i])
                compact = std::clamp(compact + delta * 10, 100, 5000);
            if (i == 2 && enabled[i])
                budget = std::clamp(budget + delta * 50, 50, 5000);
        } else if (menu == '4') {
            if (add_conn) {
                if (key == Key::Enter) {
                    add_conn = false;
                    if (i == 0) {
                        open('a');
                    } else {
                        reset();
                        note = i == 1 ? "SSH target (user@server)" : "HTTPS URL (https://host)";
                    }
                }
                return true;
            }
            if (ch == 4 && i > 0 && i < 4) {
                connected[i] = !connected[i];
                if (!connected[i] && active == i)
                    active = 0;
                note = std::string(connected[i] ? "Connected " : "Disconnected ") + rows[i].title;
            }
            if (key == Key::Enter) {
                if (i == 4) {
                    add_conn = true;
                    reset();
                } else if (!connected[i]) {
                    connected[i] = true;
                    note = rows[i].title + " connected · use /new or /chats";
                } else {
                    note = rows[i].title + " already connected · use /new or /chats";
                }
            }
        } else if (menu == '6' && key == Key::Enter) {
            selected_security = i;
            note = "Security " + rows[i].title;
        } else if ((menu == '7' || menu == '8') && (key == Key::Enter || key == Key::Toggle)) {
            enabled[i] = !enabled[i];
        } else if (menu == '9' && key == Key::Enter) {
            if (auth_confirm) {
                auth_confirm = false;
                note = i == 1 ? "Started provider sign-in" : "Kept current sign-in";
                reset();
            } else if (auth_connected[i]) {
                auth_confirm = true;
                reset();
            } else {
                auth_connected[i] = true;
                note = "Connected " + rows[i].title;
            }
        } else if (menu == 'd' && key == Key::Enter) {
            selected_agent = i;
            note = "Agent " + agent_names[i];
        } else if (menu == 'i' && (key == Key::Enter || key == Key::Toggle)) {
            hook_enabled[i] = !hook_enabled[i];
        } else if (menu == 'k' && key == Key::Enter) {
            const Strings defaults = {"~/nubols-agent", "/home/nebula/workspace", "/srv/app"};
            new_chat_rt = i;
            new_chat_dir = defaults[i];
            reset();
        } else if (menu == 'l' && key == Key::Enter) {
            if (i == 1)
                open('a');
            else
                note = "Selected " + rows[i].title;
        } else if (key == Key::Enter) {
            note = rows[i].title;
        }
        return true;
    }
};
} // namespace

int main() {
    RawMode term;
    if (!term.enter())
        return 1;
    std::cout << "\033[?1049h" << kHideCursor << kDisableWrap;
    Gallery gallery;
    bool redraw = true;
    for (;;) {
        if (redraw || gallery.animated() || gallery.cols != std::max(1, terminal_cols() - 1) ||
            gallery.height != std::max(1, terminal_rows() - 1))
            gallery.draw();
        unsigned char ch = 0;
        int read_count = timed_byte(STDIN_FILENO, ch, 150);
        if (read_count == 0)
            break;
        redraw = read_count == 1;
        if (redraw && !gallery.handle(ch))
            break;
    }
    std::cout << c(kReset) << kShowCursor << kEnableWrap << "\033[?1049l" << std::flush;
}
