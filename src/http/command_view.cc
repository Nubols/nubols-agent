#include "http/command_view.hpp"
#include "session/session_explain.hpp"
#include <iomanip>
#include <sstream>
static std::string http_command_text(const nebula::runtime::CommandOutcome& result, const std::string& chat) {
    std::ostringstream output;
    for (const auto& item : result.output) {
        if (item.kind == "field") {
            output << std::left << std::setw(10) << item.label;
            for (size_t i = 0; i < item.values.size(); ++i) {
                if (i)
                    output << " · ";
                output << item.values[i];
            }
            output << "\n";
        } else if (item.kind == "heading")
            output << item.label << "\n";
        else if (item.kind == "list")
            output << "  /" << std::left << std::setw(16) << item.label << item.values.front() << "\n";
        else if (item.kind == "session") {
            const auto session = explain_session(chat);
            output << session.model.value << "  ·  " << session.reasoning_effort.value << "  ·  " << session.agent << "\n";
        } else if (item.kind != "context")
            output << item.label;
    }
    return output.str();
}

nlohmann::json http_command_result(const nebula::runtime::CommandOutcome& result, const std::string& chat, const std::string& name) {
    std::string text = http_command_text(result, chat);
    std::string format = "text";
    if (!result.run_agent) {
        if (text.empty())
            text = "Command completed.";
        if (name == "context") {
            format = "context";
            text = "Context snapshot";
        } else if (name == "help") {
            format = "help";
            text = "Command catalog";
        } else if (name == "usage" && result.data.contains("daily")) {
            format = "usage";
            text = "Usage snapshot";
        } else if (name == "config" && result.data.contains("auto_compact")) {
            format = "config";
            text = "Configuration snapshot";
        }
    }
    auto output = nlohmann::json::array();
    for (const auto& item : result.output)
        output.push_back({{"kind", item.kind}, {"label", item.label}, {"values", item.values}});
    return {{"type", "command_result"}, {"command", name},     {"format", format},
            {"content", text},          {"data", result.data}, {"output", std::move(output)}};
}
