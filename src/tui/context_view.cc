#include "tui/context_view.hpp"
#include "tui/colors.hpp"
#include "tui/fields.hpp"
#include <algorithm>
#include <cmath>
#include <iostream>

using json = nebula::Json;

static std::string fmt_int(long long value) {
    bool neg = value < 0;
    std::string s = std::to_string(neg ? -value : value);
    for (int i = static_cast<int>(s.size()) - 3; i > 0; i -= 3)
        s.insert(static_cast<size_t>(i), ",");
    return neg ? "-" + s : s;
}

// Where the context window came from, so a guessed default is never mistaken for a known limit.
static std::string context_limit_note(const nebula::Json& snapshot) {
    if (snapshot.value("limit_estimated", false))
        return " · default limit (model window unknown)";
    const auto source = snapshot.value("limit_source", std::string());
    if (source == "provider")
        return " · window reported by the provider";
    if (source == "config" || source == "agent")
        return " · " + source + " limit";
    if (source == "ollama model maximum")
        return " · Ollama model maximum; the server may serve less (set num_ctx or OLLAMA_CONTEXT_LENGTH)";
    return source.empty() ? "" : " · window from " + source;
}

void tui::render_context(const json& snapshot) {
    const int limit = snapshot.value("limit", 0);
    const bool autoc = snapshot.value("auto_summarize", true);
    const auto measurement = snapshot.value("measurement", json::object());
    const bool exact_tokens = !snapshot.value("estimated", true);
    const long long input_tokens = measurement.value("input", -1LL);
    const long long output_tokens = measurement.value("output", -1LL);
    const long long total_tokens = measurement.value("total", -1LL);
    const long long usage_messages = measurement.value("messages", 0LL);
    const long long used = snapshot.value("used", 0LL);
    const double ratio = std::min(1.0, static_cast<double>(used) / std::max(1, limit));
    const int pct = static_cast<int>(std::round(ratio * 100));
    const char* reset = tui::c(tui::kReset);
    const char* label = tui::c(tui::kGray);
    const char* muted = label;
    const char* yellow = tui::c(tui::kCompactMarker);
    const char* enabled = tui::c(tui::kSuccess);
    const char* disabled = tui::c(tui::kOff);
    const char* filled_style = tui::c(tui::kContextFill);
    const char* empty_style = tui::c(tui::kEmptyFill);
    const size_t columns = tui::field_columns();
    constexpr size_t indent = 10;
    const int bar_width = int(std::max(size_t(1), std::min(size_t(30), columns > indent ? columns - indent : size_t(1))));
    const int filled = int(ratio * bar_width);
    const double compact_ratio = std::clamp(double(snapshot.value("auto_compact_threshold", 0)) / std::max(1, limit), 0.0, 1.0);
    const int marker = std::clamp(int(std::round(compact_ratio * (bar_width - 1))), 0, bar_width - 1);
    auto value = tui::field_value;
    auto row = [](const std::string& name, const std::vector<std::string>& fields) {
        tui::print_fields(name, fields);
    };

    row("Context",
        {value(fmt_int(static_cast<long long>(used)) + " / " + fmt_int(limit) + " tokens"),
         std::string(muted) + (exact_tokens ? "" : "~") + std::to_string(pct) + "%" + context_limit_note(snapshot) + reset});
    std::cout << std::string(indent, ' ');
    for (int i = 0; i < bar_width; ++i) {
        std::cout << (i < filled ? filled_style : empty_style);
        if (autoc && i == marker)
            std::cout << yellow << "│";
        else
            std::cout << (i < filled ? "░" : " ");
    }
    std::cout << reset << "\n" << std::string(indent, ' ') << label;
    if (autoc) {
        std::cout << "Auto-compact at " << yellow << fmt_int(snapshot.value("auto_compact_threshold", 0)) << " tokens" << muted
                  << " · ~" << int(std::round(compact_ratio * 100)) << "%";
    } else
        std::cout << "Auto-compact disabled";
    std::cout << reset << "\n";

    if (exact_tokens && input_tokens >= 0) {
        std::vector<std::string> tokens{value(fmt_int(input_tokens) + " input")};
        if (output_tokens >= 0)
            tokens.push_back(value(fmt_int(output_tokens) + " output"));
        const auto cached = measurement.value("cached", 0LL);
        if (cached > 0)
            tokens.push_back(value(fmt_int(cached) + " cached"));
        row("", tokens);
    } else if (total_tokens >= 0) {
        row("", {std::string(muted) + "Last measured " + fmt_int(total_tokens) + " tokens at " +
                 fmt_int(static_cast<long long>(usage_messages)) + " messages" + reset});
    }
    std::cout << "\n";

    const int tool_calls = snapshot.value("tool_calls", 0);
    const bool explanation = snapshot.value("session_known", false);
    if (explanation) {
        row("Model",
            {value(snapshot.value("model", std::string{}).empty() ? "(none)" : snapshot.value("model", std::string{})),
             value(snapshot.value("provider", std::string{}).empty() ? "(none)" : snapshot.value("provider", std::string{}))});
        row("Effort", {value(snapshot.value("effort", std::string{}).empty() ? "(none)" : snapshot.value("effort", std::string{}))});
    }
    std::vector<std::string> state{value(fmt_int(snapshot.value("messages", 0LL)) + " messages"),
                                   value(fmt_int(snapshot.value("sent_messages", 0LL)) + " in context"),
                                   value(fmt_int(snapshot.value("tools_available", 0)) + " tools")};
    if (tool_calls)
        state.push_back(value(fmt_int(tool_calls) + " calls"));
    row("Session", state);
    row("Memory", {value("Auto-compact ") + (autoc ? enabled : disabled) + (autoc ? "ON" : "OFF") + reset});
    if (explanation) {
        if (snapshot.value("has_agent", false))
            row("Agent", {value(snapshot.value("agent", std::string{}))});
        if (!snapshot.value("kind", std::string{}).empty() && snapshot.value("kind", std::string{}) != "chat")
            row("Kind", {value(snapshot.value("kind", std::string{}))});
        if (snapshot.value("hooks_paused", false))
            row("Hooks", {std::string(yellow) + "Paused" + reset});
    }

    json compact = snapshot.value("compaction", json::object());
    if (compact.is_object() && !compact.empty()) {
        row("Memory", {value("compact " + fmt_int(compact.value("start", 0)) + "–" + fmt_int(compact.value("end", 0))),
                       std::string(muted) + "full chat retained" + reset});
    }

    json cumulative = snapshot.value("cumulative_usage", json::object());
    if (cumulative.is_object() && cumulative.value("requests", 0) > 0) {
        const long long input = cumulative.value("prompt_tokens", 0LL);
        const long long cached = cumulative.value("cached_tokens", 0LL);
        std::vector<std::string> totals{value(fmt_int(cumulative.value("total_tokens", 0LL)) + " tokens"),
                                        value(fmt_int(input) + " in"),
                                        value(fmt_int(cumulative.value("completion_tokens", 0LL)) + " out")};
        if (cached > 0) {
            const int cached_pct = input > 0 ? int(std::round(100.0 * cached / input)) : 0;
            totals.push_back(value(fmt_int(cached) + " cached") + muted + " " + std::to_string(cached_pct) + "%" + reset);
        }
        row("Total", totals);
    }
    const auto breakdown = snapshot.value("usage_breakdown", json::object());
    if (breakdown.size() > 1) {
        std::vector<std::string> fields;
        for (const std::string name : {"chat", "compact", "title"}) {
            if (breakdown.contains(name))
                fields.push_back(value(fmt_int(breakdown[name].value("tokens", 0LL)) + " " + name + " tokens"));
        }
        row("Usage", fields);
    }
    const auto ledger = snapshot.value("ledger", json::object());
    if (ledger.value("requests", 0LL) > 0) {
        std::vector<std::string> fields{value(fmt_int(ledger.value("requests", 0LL)) + " requests"),
                                        value(fmt_int(ledger.value("success", 0LL)) + " successful")};
        if (ledger.value("missing_usage", 0LL) > 0)
            fields.push_back(value(fmt_int(ledger["missing_usage"].get<long long>()) + " missing usage"));
        if (ledger.value("error", 0LL) > 0)
            fields.push_back(std::string(tui::c(tui::kError)) + fmt_int(ledger["error"].get<long long>()) + " errors" + reset);
        if (ledger.value("cancelled", 0LL) > 0)
            fields.push_back(std::string(yellow) + fmt_int(ledger["cancelled"].get<long long>()) + " cancelled" + reset);
        row("Ledger", fields);
    } else if (cumulative.value("requests", 0) > 0) {
        row("Ledger", {value(fmt_int(cumulative.value("requests", 0)) + " requests with usage")});
    }

    if (ratio >= 0.85)
        std::cout << "\033[33m[!] Approaching context limit - run /compact to summarize.\033[0m\n";
}
