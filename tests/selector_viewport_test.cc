#include "tui/selector.hpp"

#include <cstdlib>
#include <iostream>
#include <string>

namespace {

void require(bool condition, const std::string& message) {
    if (condition)
        return;
    std::cerr << "FAIL: " << message << "\n";
    std::exit(1);
}

void require_window(const tui::LiveSelectViewport& viewport, int begin, int end, bool hidden_above, bool hidden_below,
                    const std::string& context) {
    require(viewport.begin == begin, context + ": correct first global index");
    require(viewport.end == end, context + ": correct exclusive end index");
    require(viewport.hidden_above == hidden_above, context + ": correct hidden-above state");
    require(viewport.hidden_below == hidden_below, context + ": correct hidden-below state");
}

} // namespace

int main(int argc, char** argv) {
    if (argc > 1) {
        std::vector<std::string> options;
        for (int i = 0; i < 40; ++i)
            options.push_back("Option " + std::to_string(i) + " 界界界 with a long\ndescription that should truncate");
        const std::string mode = argv[1];
        if (mode == "numeric") {
            std::vector<tui::SettingRow> rows(2);
            rows[0].label = "Token budget";
            rows[0].value = 1000000;
            rows[0].numeric = true;
            rows[0].minimum = 50000;
            rows[0].maximum = 5000000;
            rows[0].step = 50000;
            rows[1].label = "Auto-compact";
            rows[1].enabled = true;
            rows[1].value = 100000;
            rows[1].numeric = true;
            rows[1].minimum = 100000;
            rows[1].step = 10000;
            const auto selected = tui::settings_select("Space toggle; arrows adjust", rows);
            std::cout << "RESULT:" << selected[0].enabled << ":" << selected[0].value << ":" << selected[1].value << "\n";
            return 0;
        }
        if (mode == "single") {
            const int choice = tui::select("Choose:", options);
            std::cout << "RESULT:" << choice << "\n";
        } else if (mode == "multi") {
            const auto checked = tui::multi_select("Choose:", options, std::vector<bool>(40, false));
            std::cout << "RESULT:";
            for (size_t i = 0; i < checked.size(); ++i)
                if (checked[i])
                    std::cout << i << ",";
            std::cout << "\n";
        } else {
            std::vector<bool> paused(40, false), stopped(40, false);
            auto rows = [&] {
                std::vector<tui::LiveSelectRow> result;
                for (size_t i = 0; i < options.size(); ++i) {
                    tui::LiveSelectRow row;
                    row.title = (stopped[i] ? "Stopped " : paused[i] ? "Paused " : "") + options[i];
                    result.push_back(row);
                }
                return result;
            };
            tui::LiveSelectSearch search;
            search.enabled = (mode == "search");
            const int choice = tui::live_select_rows("Choose:", rows, 120, 0, false, {},
                                                     [&](int index, char action) {
                                                         if (action == 's')
                                                             paused[size_t(index)] = !paused[size_t(index)];
                                                         if (action == 'x')
                                                             stopped[size_t(index)] = true;
                                                     },
                                                     search)
                                   .index;
            std::cout << "RESULT:" << choice << "\n";
        }
        return 0;
    }
    using tui::calculate_live_select_viewport;

    require_window(calculate_live_select_viewport(100, 0, 20), 0, 20, false, true, "initial page");
    require_window(calculate_live_select_viewport(100, 19, 20, 0), 0, 20, false, true, "selection at lower edge");
    require_window(calculate_live_select_viewport(100, 20, 20, 0), 1, 21, true, true, "scroll down one row");
    require_window(calculate_live_select_viewport(100, 99, 20, 1), 80, 100, true, false, "wrap to final row");
    require_window(calculate_live_select_viewport(100, 0, 20, 80), 0, 20, false, true, "wrap to first row");

    require_window(calculate_live_select_viewport(3, 1, 1), 1, 2, true, true, "tiny terminal capacity");
    require_window(calculate_live_select_viewport(4, 3, 20, 50), 0, 4, false, false, "capacity larger than data");
    require_window(calculate_live_select_viewport(5, 4, 3, 97), 2, 5, true, false, "row list shrank");
    require_window(calculate_live_select_viewport(0, 0, 20), 0, 0, false, false, "empty list");

    std::vector<tui::LiveSelectRow> models(3);
    models[0].title = "Claude Haiku 5.5";
    models[0].suffix = "  Claude Code";
    models[1].title = "Kimi K2.6";
    models[1].suffix = "  OpenCode Go";
    models[2].title = "GPT-5.6";
    models[2].suffix = "  ChatGPT";
    require(tui::filter_rows(models, "") == std::vector<int>({0, 1, 2}), "empty search keeps every row");
    require(tui::filter_rows(models, "  HAIKU ") == std::vector<int>({0}), "search ignores case and padding");
    require(tui::filter_rows(models, "opencode kimi") == std::vector<int>({1}), "every term matches title or suffix");
    require(tui::filter_rows(models, "claude gpt").empty(), "terms must all match one row");

    std::cout << "PASS: live selector viewport\n";
    return 0;
}
