#pragma once
#include <string>

// How the user fixes a provider's sign-in from a terminal. The runtime only
// says which provider needs it ("provider_setup"): each app shows its own way.
inline std::string provider_setup_hint(const std::string& provider) {
    if (provider.empty())
        return "";
    const std::string name = provider == "claude-agent"                                                      ? " claude"
                             : provider == "openai-chatgpt"                                                  ? " chatgpt"
                             : provider == "opencode-go"                                                     ? " opencode"
                             : provider == "antigravity" || provider == "openrouter" || provider == "ollama" ? " " + provider
                                                                                                             : "";
    return "Run /auth" + name + " to set it up.";
}
