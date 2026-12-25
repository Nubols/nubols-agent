#include "agent/prompt.hpp"
#include "config/builtin_agents.hpp"
#include "platform/process.hpp"
#include "runtime/runtime_info.hpp"

#include <chrono>
#include <ctime>
#include <iomanip>
#include <sstream>

static std::string current_date() {
    auto now = std::chrono::system_clock::now();
    std::time_t t = std::chrono::system_clock::to_time_t(now);
    std::tm local = nebula::platform::local_time(t);

    std::ostringstream out;
    out << std::put_time(&local, "%Y-%m-%d");
    return out.str();
}

std::string render_instructions(const std::string& text, const std::string& model) {
    std::string out;
    std::size_t position = 0;
    while (true) {
        const auto open = text.find("{{", position);
        if (open == std::string::npos)
            return out + text.substr(position);
        out += text.substr(position, open - position);
        if (text.compare(open, 8, "{{date}}") == 0) {
            out += current_date();
            position = open + 8;
        } else if (text.compare(open, 9, "{{model}}") == 0) {
            out += model.empty() ? "unknown" : model;
            position = open + 9;
        } else {
            // Not ours: braces are common in code and templates.
            out += '{';
            position = open + 1;
        }
    }
}

std::string build_hard_prompt(const std::optional<std::string>& own_instructions, const std::string& model) {
    // Tools reach every provider natively, with their schemas; the prompt does not list them.
    std::string p = render_instructions(own_instructions ? *own_instructions : bundled_instructions(), model);
    const std::string external_context = nebula::runtime::external_system_context();
    if (!external_context.empty()) {
        p += "\n\n## External Runtime Context\n\n";
        p += "The following authoritative context is supplied by the runtime host:\n\n";
        p += external_context;
    }
    while (!p.empty() && p.back() == '\n')
        p.pop_back();
    return p;
}
