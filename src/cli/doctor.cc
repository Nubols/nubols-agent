#include "cli/doctor.hpp"

#include "auth/api_key_store.hpp"
#include "auth/codex_auth.hpp"
#include "auth/firecrawl_auth.hpp"
#include "config/agent_md.hpp"
#include "config/config.hpp"
#include "platform/fs.hpp"
#include "platform/process.hpp"
#include "platform/sandbox.hpp"
#include "platform/terminal.hpp"
#include "remote/antigravity_source.hpp"
#include "remote/claude_cli_source.hpp"
#include "remote/model_catalog.hpp"
#include "remote/model_registry.hpp"
#include "remote/provider_discovery.hpp"
#include "runtime/paths.hpp"
#include "runtime/runtime_info.hpp"
#include "runtime/wsl_side.hpp"
#include "session/session.hpp"
#include "util/json_io.hpp"

#include <chrono>
#include <cstdlib>
#include <ctime>
#include <filesystem>
#include <future>
#include <iomanip>
#include <iostream>

namespace fs = std::filesystem;
using json = nebula::Json;

namespace {

std::string env(const char* name) {
    const char* value = std::getenv(name);
    return value && *value ? value : "";
}

bool on_path(const std::string& program) {
    return nebula::platform::executable_on_path(program);
}

std::string age_text(long long seconds) {
    if (seconds < 120)
        return "just now";
    if (seconds < 7200)
        return std::to_string(seconds / 60) + " minutes ago";
    if (seconds < 2 * 86400)
        return std::to_string(seconds / 3600) + " hours ago";
    return std::to_string(seconds / 86400) + " days ago";
}

// The provider the next chat uses: config "provider", else the model's prefix.
// "saved with /auth" reads as-is; anything else is where the key came from.
std::string key_origin(const std::string& source) {
    if (source.rfind("saved", 0) == 0)
        return "key " + source;
    return "key from " + (source.empty() ? std::string("configuration") : source);
}

std::pair<std::string, std::string> active_route() {
    const json cfg = load_config();
    std::string provider = cfg.value("provider", "");
    const std::string model = config_get_model();
    if (provider.empty() && model.find('/') != std::string::npos)
        provider = model.substr(0, model.find('/'));
    return {provider, model};
}

struct Reachability {
    size_t models = 0;
    std::string warning;
};

Reachability probe(const std::string& provider) {
    Reachability result;
    result.models = discover_provider_models(provider, &result.warning).size();
    return result;
}

} // namespace

std::vector<DoctorCheck> run_doctor_checks() {
    std::vector<DoctorCheck> checks;
    auto add = [&](const std::string& section, const std::string& name, const std::string& status, const std::string& detail) {
        checks.push_back({section, name, status, detail});
    };
    const auto route = active_route();
    const std::string active_provider = route.first, active_model = route.second;
    const json cfg = load_config();

    // Start slow checks first; they finish while the local ones run.
    const bool has_openrouter_key = !resolve_api_key("openrouter").key.empty();
    const bool has_opencode_key = !resolve_api_key("opencode-go").key.empty();
    auto ollama = std::async(std::launch::async, probe, std::string("ollama"));
    auto openrouter =
        has_openrouter_key ? std::async(std::launch::async, probe, std::string("openrouter")) : std::future<Reachability>();
    auto opencode = has_opencode_key ? std::async(std::launch::async, probe, std::string("opencode-go")) : std::future<Reachability>();
    auto claude = std::async(std::launch::async, [] {
        return claude_cli_status();
    });
    auto in_wsl = std::async(std::launch::async, [] {
        return nebula::runtime::wsl::look_in_wsl();
    });
    auto antigravity = std::async(std::launch::async, [] {
        return antigravity_status();
    });

    // Installation.
    const json version = nebula::runtime::version_json();
    const json build = version.value("build", json::object());
    std::string version_detail = version.value("version", "") + " (" + build.value("revision", "unknown");
    if (build.value("dirty", false))
        version_detail += ", uncommitted changes";
    version_detail += ")";
    add("Installation", "Version", build.value("dirty", false) ? "warn" : "ok", version_detail);
    add("Installation", "Executable", "ok", version["installation"].value("executable", ""));
    add("Installation", "Platform", "ok",
        version["installation"].value("os", "") + " " + version["installation"].value("architecture", ""));

    // Paths.
    const fs::path workspace = nebula::runtime::workspace_root();
    const fs::path state = nebula::runtime::nebula_root();
    add("Paths", "Workspace", fs::is_directory(workspace) ? "ok" : "fail", workspace.string());
    std::error_code error;
    fs::create_directories(state, error);
    const bool writable = !error && fs::is_directory(state, error);
    add("Paths", "State directory", writable ? "ok" : "fail",
        state.string() + (writable ? "" : " (not writable: chats and sign-ins cannot be saved)"));
    size_t chats = 0;
    for (const auto& entry : fs::directory_iterator(state / "chats", error))
        if (entry.path().extension() == ".json")
            ++chats;
    add("Paths", "Saved chats", "ok", std::to_string(chats));
    add("Paths", "Saved keys", "ok",
        credential_helper_enabled() ? "OS keychain through NUBOLS_CREDENTIAL_HELPER"
                                    : "owner-only files in " + (state / "oauth").string());
    add("Paths", "Command logs", "ok",
        env("NUBOLS_COMMAND_LOGS") == "0" ? "off (NUBOLS_COMMAND_LOGS=0)"
                                          : "long outputs kept in " + command_log_directory() + ", deleted with their chat");

    // Active model.
    const std::string provider_source = config_value_source("provider");
    const auto default_profile = load_default_agent_file();
    const std::string model_source = !env("NUBOLS_MODEL").empty() ? "NUBOLS_MODEL"
                                     : default_profile            ? default_profile->source_file
                                                                  : "";
    if (active_model.empty())
        add("Model", "Default model", "warn",
            "none chosen; set model: on the Default agent (" + nebula_dir() + "/agents/default.md) or pick one with /models");
    else
        add("Model", "Default model", "ok", active_model + (model_source.empty() ? "" : " (from " + model_source + ")"));
    if (const auto leftovers = config_leftover_agent_settings_message(); !leftovers.empty())
        add("Model", "Old settings", "warn", leftovers);
    add("Model", "Provider", active_provider.empty() ? "warn" : "ok",
        active_provider.empty() ? "none configured"
                                : active_provider + (provider_source.empty() ? "" : " (from " + provider_source + ")"));
    if (!active_model.empty()) {
        const auto window = model_context_window_details(active_provider, active_model);
        add("Model", "Context window", "ok", std::to_string(window.tokens) + " tokens (" + window.source + ")");
    }

    // Providers: credentials by source, then reachability.
    std::vector<std::pair<std::string, bool>> provider_ready;
    auto credential = [&](const std::string& id, const std::string& label, const std::string& hint) {
        const auto resolved = resolve_api_key(id);
        if (!resolved.key.empty())
            add("Providers", label, "ok", key_origin(resolved.source));
        else
            add("Providers", label, id == active_provider ? "fail" : "off", "no key; " + hint);
        provider_ready.push_back({id, !resolved.key.empty()});
    };

    const bool chatgpt = chatgpt_has_credentials();
    add("Providers", "ChatGPT plan", chatgpt ? "ok" : (active_provider == "openai-chatgpt" ? "fail" : "off"),
        chatgpt ? "signed in" : "not signed in; run /auth chatgpt");
    provider_ready.push_back({"openai-chatgpt", chatgpt});

    const json claude_status = claude.get();
    const std::string claude_state = claude_status.value("status", "unavailable");
    const bool claude_ready = claude_state == "connected";
    add("Providers", "Claude Code", claude_ready ? "ok" : (active_provider == "claude-agent" ? "fail" : "off"),
        claude_ready                   ? "connected (" + claude_cli_executable() + ")"
        : claude_state == "signed_out" ? "installed but not signed in; run /auth claude (" + claude_cli_executable() + ")"
                                       : "claude CLI not found on PATH");
    provider_ready.push_back({"claude-agent", claude_ready});

    const json agy_status = antigravity.get();
    const std::string agy_state = agy_status.value("status", "unavailable");
    const bool agy_ready = agy_state == "connected";
    add("Providers", "Antigravity", agy_ready ? "ok" : (active_provider == "antigravity" ? "fail" : "off"),
        agy_ready                   ? "connected (" + antigravity_executable() + ")"
        : agy_state == "signed_out" ? "installed but not signed in; run /auth antigravity (" + antigravity_executable() + ")"
                                    : "agy CLI not found on PATH");
    provider_ready.push_back({"antigravity", agy_ready});

    // Folders in WSL use the programs there.
    if (const auto found = in_wsl.get()) {
        const std::string where = found->distro + ": ";
        const bool only_wsl = nebula::runtime::wsl::setup().mode == "wsl";
        add("Providers", "Claude Code (WSL)", found->claude.empty() ? "off" : "ok",
            where + (!found->error.empty()                         ? found->error
                     : !found->claude.empty()                      ? found->claude
                     : only_wsl || claude_cli_executable().empty() ? "not installed"
                                                                   : "not installed; folders there use the one on Windows"));
        add("Providers", "Antigravity (WSL)", found->antigravity.empty() ? "off" : "ok",
            where + (!found->error.empty()         ? found->error
                     : !found->antigravity.empty() ? found->antigravity
                                                   : "not installed; folders there need it"));
    }

    credential("opencode-go", "OpenCode Go", "run /auth opencode or set NUBOLS_OPENCODE_GO_API_KEY");
    if (opencode.valid()) {
        const auto result = opencode.get();
        if (!result.warning.empty())
            add("Providers", "OpenCode Go reachability", "warn", result.warning);
        else
            add("Providers", "OpenCode Go reachability", "ok", std::to_string(result.models) + " models at " + opencode_go_base_url());
    }
    credential("openrouter", "OpenRouter", "run /auth openrouter or set NUBOLS_OPENROUTER_API_KEY");
    if (openrouter.valid()) {
        const auto result = openrouter.get();
        if (!result.warning.empty())
            add("Providers", "OpenRouter reachability", active_provider == "openrouter" ? "fail" : "warn", result.warning);
        else
            add("Providers", "OpenRouter reachability", "ok", std::to_string(result.models) + " models at " + openrouter_base_url());
    }

    {
        const auto result = ollama.get();
        const bool up = result.models > 0;
        std::string detail =
            up ? std::to_string(result.models) + " models at " + ollama_base_url() : "not running at " + ollama_base_url();
        if (!result.warning.empty())
            detail = result.warning;
        add("Providers", "Ollama", up ? "ok" : (active_provider == "ollama" ? "fail" : "off"), detail);
        provider_ready.push_back({"ollama", up});
    }

    // Direct API keys (anthropic, openai and other endpoints) use the generic key.
    if (active_provider == "anthropic" || active_provider == "openai" ||
        (!active_provider.empty() && !find_provider(active_provider) && active_provider != "claude-agent")) {
        const auto resolved = resolve_api_key(active_provider);
        add("Providers", "API key (" + active_provider + ")", resolved.key.empty() ? "warn" : "ok",
            resolved.key.empty() ? "no key; set api_key in config or NUBOLS_API_KEY (fine for keyless local servers)"
                                 : key_origin(resolved.source));
        add("Providers", "Endpoint", "ok", config_get_url());
    }

    // Cloud providers: a token in the environment, or the vendor CLI at request time.
    struct Cloud {
        const char* id;
        const char* label;
        std::vector<const char*> resource;
        const char* cli;
    };
    for (const Cloud& cloud : {Cloud{"azure", "Azure OpenAI", {"AZURE_RESOURCE_NAME", "AZURE_COGNITIVE_SERVICES_RESOURCE_NAME"}, "az"},
                               Cloud{"google-vertex", "Vertex AI", {"GOOGLE_CLOUD_PROJECT", "GCLOUD_PROJECT"}, "gcloud"},
                               Cloud{"amazon-bedrock", "Amazon Bedrock", {"AWS_REGION", "AWS_DEFAULT_REGION"}, ""}}) {
        std::string resource;
        for (const char* name : cloud.resource)
            if (resource.empty() && !env(name).empty())
                resource = name;
        const auto resolved = resolve_api_key(cloud.id);
        const bool cli = *cloud.cli && on_path(cloud.cli);
        const bool active = active_provider == cloud.id;
        if (resolved.key.empty() && !cli && resource.empty()) {
            add("Providers", cloud.label, active ? "fail" : "off", "not configured");
            continue;
        }
        std::string detail = resource.empty() ? std::string("no ") + cloud.resource.front() : std::string("resource from ") + resource;
        detail += resolved.key.empty() ? (cli ? std::string(", token from the ") + cloud.cli + " CLI" : ", no credential")
                                       : ", credential from " + resolved.source;
        const bool ready = !resource.empty() && (!resolved.key.empty() || cli);
        add("Providers", cloud.label, ready ? "ok" : (active ? "fail" : "warn"), detail);
    }

    // Tools.
    const auto firecrawl = firecrawl_api_key();
    add("Tools", "Web search (Firecrawl)", firecrawl.empty() ? "warn" : "ok",
        firecrawl.empty()
            ? "no key: keyless requests are rate limited; run /auth firecrawl"
            : std::string("key ") + (firecrawl_stored_api_key().empty() ? "from NUBOLS_FIRECRAWL_API_KEY" : "saved with /auth"));
    const std::string sandbox = nebula::platform::sandbox_mechanism();
    add("Tools", "Sandbox", sandbox.empty() ? "warn" : "ok",
        !sandbox.empty()                        ? "available (" + sandbox + ")"
        : nebula::platform::sandbox_supported() ? "unavailable on this kernel: sandbox mode refuses to run commands"
                                                : std::string("not available on ") + nebula::platform::os_name());
    for (const char* program : {"git", "bash"})
        add("Tools", program, on_path(program) ? "ok" : "warn", on_path(program) ? "found" : "not found on PATH");

    // Model catalog.
    add("Catalog", "Model registry", "ok", model_registry_source());
    const json meta = nebula::json_io::load_object((state / "cache" / "models.meta.json").string());
    const bool fetch_enabled = env("NUBOLS_MODELS_FETCH") != "0" && cfg.value("model_registry_fetch", true);
    if (const long long checked = meta.value("checked_at", 0LL); checked > 0) {
        const long long age = static_cast<long long>(std::time(nullptr)) - checked;
        add("Catalog", "Last refresh", age > 7 * 86400 && fetch_enabled ? "warn" : "ok", age_text(age));
    } else {
        add("Catalog", "Last refresh", "ok", fetch_enabled ? "never; the TUI refreshes it daily" : "never");
    }
    add("Catalog", "Daily refresh", "ok", fetch_enabled ? "on" : "off");
    return checks;
}

json doctor_json(const std::vector<DoctorCheck>& checks) {
    json list = json::array();
    int failures = 0, warnings = 0;
    for (const auto& check : checks) {
        list.push_back({{"section", check.section}, {"name", check.name}, {"status", check.status}, {"detail", check.detail}});
        failures += check.status == "fail";
        warnings += check.status == "warn";
    }
    return {{"checks", list}, {"failures", failures}, {"warnings", warnings}};
}

int run_doctor(const CliOptions& options) {
    nebula::runtime::configure_paths({options.workspace_root, options.nebula_dir});
    configure_model_registry((nebula::runtime::nebula_root() / "cache").string());
    const auto checks = run_doctor_checks();
    const json report = doctor_json(checks);
    if (options.batch_output == BatchOutputFormat::Json) {
        std::cout << report.dump(2) << "\n";
        return report["failures"].get<int>() ? 1 : 0;
    }
    const bool color = nebula::platform::is_stdout_tty() && env("NO_COLOR").empty();
    auto mark = [&](const std::string& status) {
        const char* code = status == "ok" ? "32" : status == "warn" ? "33" : status == "fail" ? "31" : "2";
        std::string label = status == "off" ? "--" : status;
        label.resize(4, ' ');
        return color ? "\033[" + std::string(code) + "m" + label + "\033[0m" : label;
    };
    std::string section;
    for (const auto& check : checks) {
        if (check.section != section) {
            section = check.section;
            std::cout << (section == checks.front().section ? "" : "\n") << section << "\n";
        }
        std::cout << "  " << mark(check.status) << "  " << std::left << std::setw(26) << check.name << check.detail << "\n";
    }
    const int failures = report["failures"], warnings = report["warnings"];
    std::cout << "\n"
              << (failures ? std::to_string(failures) + " problem" + (failures == 1 ? "" : "s") : std::string("No problems"))
              << (warnings ? ", " + std::to_string(warnings) + " warning" + (warnings == 1 ? "" : "s") : std::string())
              << ". Keys are never printed; this report is safe to share.\n";
    return failures ? 1 : 0;
}
