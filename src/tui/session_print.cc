#include "tui/session_print.hpp"
#include "tui/colors.hpp"
#include "tui/runtime.hpp"
#include "tui/terminal_capture.hpp"
#include "tui/transcript.hpp"

#include <iostream>
#include <iterator>
#include <random>
#include <sstream>

using json = nlohmann::json;

void print_banner(const json& custom) {
    if (custom.is_string()) {
        std::cout << tui::c(tui::kBlue) << custom.get<std::string>() << tui::c(tui::kReset) << "\n";
        return;
    }
    std::cout << tui::c(tui::kBlue)
              << "                                                              \n"
                 "   ██████   █████            █████              ████          \n"
                 "   ░░██████ ░░███            ░░███              ░░███         \n"
                 "    ░███░███ ░███  █████ ████ ░███████   ██████  ░███   █████ \n"
                 "    ░███░░███░███ ░░███ ░███  ░███░░███ ███░░███ ░███  ███░░  \n"
                 "    ░███ ░░██████  ░███ ░███  ░███ ░███░███ ░███ ░███ ░░█████ \n"
                 "    ░███  ░░█████  ░███ ░███  ░███ ░███░███ ░███ ░███  ░░░░███\n"
                 "    █████  ░░█████ ░░████████ ████████ ░░██████  █████ ██████ \n"
                 "   ░░░░░    ░░░░░   ░░░░░░░░ ░░░░░░░░   ░░░░░░  ░░░░░ ░░░░░░  \n"
              << tui::c(tui::kReset) << "\n";
}

void print_banner() {
    const auto banner = tui::runtime().get("/frontend/banner");
    print_banner(banner.at("custom").get<bool>() ? banner.at("text") : json(nullptr));
}

static void print_settings(const json& info) {
    const char* sep = tui::c(tui::kGray);
    const char* rs = tui::c(tui::kReset);
    std::cout << sep << "  ·  " << rs << info.at("reasoning_effort").get<std::string>() << sep << "  ·  " << rs
              << info.at("security_mode_title").get<std::string>();
}

static void print_mcp_servers(const json& info) {
    for (const auto& server : info.at("mcps"))
        std::cout << tui::c(tui::kSlate) << "[mcp]" << tui::c(tui::kReset) << " " << server.at("name").get<std::string>()
                  << tui::c(tui::kGray) << "  " << server.at("detail").get<std::string>() << "\n";
}

void print_session_info(const json& info) {
    const char* sep = tui::c(tui::kGray);
    const char* rs = tui::c(tui::kReset);
    tui::set_thinking_hidden(info.at("hide_thinking"));
    std::cout << "   ";
    const auto white = tui::c(tui::kWhite);
    if (info.at("saved").get<bool>())
        std::cout << sep << "Chat " << white << info.at("title").get<std::string>() << sep << "  ·  ";
    if (info.at("model") == "")
        std::cout << tui::c(tui::kError)
                  << (info.at("provider_configured").get<bool>() ? "Pick a model with /models" : "Configure a provider with /auth");
    else
        std::cout << sep << "Model " << white << info.at("model_title").get<std::string>();
    const auto agent = info.at("agent").is_string() ? info.at("agent").get<std::string>() : "";
    std::cout << sep << "  ·  Effort " << white << info.at("reasoning_effort").get<std::string>();
    if (!info.at("default_profile").get<bool>() && !agent.empty() && agent != "default")
        std::cout << sep << "  ·  Agent " << white << agent;
    if (info.at("security_mode") != "default")
        std::cout << sep << "  ·  Security " << white << info.at("security_mode_title").get<std::string>();
    if (info.at("kind") == "subagent") {
        std::cout << sep << "  ·  " << white << "subagent";
        if (const std::string parent = info.at("parent_chat"); !parent.empty())
            std::cout << sep << "  ·  Parent " << white << parent;
    }
    std::cout << rs;
    std::cout << "\n\n";
    {
        static const char* tips[] = {"Use /models to choose a model.",
                                     "Use /effort to adjust reasoning effort.",
                                     "Use /chats to search and resume a previous conversation.",
                                     "Send a message during a response to queue a follow-up message.",
                                     "Press Ctrl+S to steer with your first queued message.",
                                     "Press Ctrl+C during a response to stop and save the partial answer.",
                                     "Use /help to explore available commands.",
                                     "Start your prompt with '!' to run bash commands."};
        static std::mt19937 random(std::random_device{}());
        static size_t next = std::uniform_int_distribution<size_t>(0, std::size(tips) - 1)(random);
        std::cout << "   " << tui::c(tui::kGray) << "Tip: " << tui::c(tui::kWhite) << tips[next++ % std::size(tips)] << rs << "\n\n";
    }
    print_mcp_servers(info);
    if (info.at("hooks").empty())
        return;
    std::cout << tui::c(tui::kCyan) << (info.at("hooks_paused").get<bool>() ? "[Hooks disabled]" : "[Hooks enabled]") << rs << "\n";
    for (const auto& hook : info.at("hooks")) {
        const std::string name = hook.at("name");
        std::cout << tui::c(tui::kCyan) << "[hook]" << rs << " " << hook.at("event").get<std::string>() << sep << "  "
                  << hook.at("detail").get<std::string>() << (name.empty() ? "" : "  name " + name) << rs << "\n";
    }
}

void print_server_info(const json& info, int port) {
    std::cout << "   " << info.at("model_title").get<std::string>();
    print_settings(info);
    std::cout << tui::c(tui::kGray) << "  ·  " << tui::c(tui::kReset) << "port " << port << "\n\n";
    print_mcp_servers(info);
}

void print_resume_context(const tui::ChatView& view) {
    const auto& messages = view.messages;
    // The native recap shows four messages. Make older saved messages available
    // above the captured terminal output when reviewing the full conversation.
    std::ostringstream earlier;
    auto* saved = std::cout.rdbuf(earlier.rdbuf());
    try {
        if (messages.size() > 4) {
            nlohmann::json prefix = nlohmann::json::array();
            for (size_t i = 0; i + 4 < messages.size(); ++i)
                prefix.push_back(messages[i]);
            tui::render_recent_messages(prefix, prefix.size(), true);
        }
    } catch (...) {
        std::cout.rdbuf(saved);
        throw;
    }
    std::cout.rdbuf(saved);
    tui::set_earlier_terminal_history(earlier.str());

    if (!view.summary.empty())
        std::cout << "\nWhere we left off:\n" << view.summary.substr(0, 1200) << "\n";
    else if (!messages.empty())
        std::cout << "\nWhere we left off:\n";
    tui::render_recent_messages(messages, 4);
}
