#include "config/config.hpp"
#include "auth/api_key_store.hpp"
#include "auth/firecrawl_auth.hpp"
#include "auth/opencode_auth.hpp"
#include "session/session.hpp"
#include "util/file_lock.hpp"
#include "util/json_io.hpp"

#include <cstdlib>
#include <filesystem>
#include <mutex>
#include <optional>

namespace fs = std::filesystem;

static std::string global_config_path() {
    return nebula_dir() + "/config.json";
}

static json merge_configs(const json& a, const json& b) {
    json out = a;
    for (auto& [key, val] : b.items()) {
        if (val.is_array() && out.contains(key) && out[key].is_array()) {
            for (auto& item : val)
                out[key].push_back(item);
        } else {
            out[key] = val;
        }
    }
    return out;
}

// Returns all candidate config.json paths ordered global → outermost workspace
// → innermost workspace. Unlike find_nebula_dirs(), we probe every ancestor's
// .nubols/ directory even if it doesn't exist yet — load_config() skips files
// that don't exist via the mtime nullopt check.
static std::vector<std::string> find_config_paths() {
    const char* home_env = std::getenv("HOME");
    fs::path home_path = home_env ? fs::path(home_env) : fs::path(".");

    std::vector<std::string> workspace;
    fs::path cur = fs::current_path();

    while (true) {
        std::error_code ec;
        if (fs::equivalent(cur, home_path, ec) || ec)
            break;
        workspace.push_back((cur / ".nubols" / "config.json").string());
        fs::path parent = cur.parent_path();
        if (parent == cur)
            break;
        cur = parent;
    }

    std::reverse(workspace.begin(), workspace.end()); // outermost first

    std::vector<std::string> result;
    result.push_back(nebula_dir() + "/config.json"); // global (~/.nubols)
    result.insert(result.end(), workspace.begin(), workspace.end());
    return result;
}

// ---- Cache ----

using MtimeEntry = std::pair<std::string, std::optional<fs::file_time_type>>;
using MtimeMap = std::vector<MtimeEntry>;

static MtimeMap snapshot_mtimes() {
    MtimeMap result;
    for (const auto& path : find_config_paths()) {
        std::error_code ec;
        auto t = fs::last_write_time(path, ec);
        result.push_back({path, ec ? std::nullopt : std::optional(t)});
    }
    return result;
}

struct ConfigCache {
    json config;
    MtimeMap snapshot;
};

static std::optional<ConfigCache> g_cache;
static std::mutex g_cache_mutex;

static bool snapshots_equal(const MtimeMap& a, const MtimeMap& b) {
    if (a.size() != b.size())
        return false;
    for (size_t i = 0; i < a.size(); ++i)
        if (a[i].first != b[i].first || a[i].second != b[i].second)
            return false;
    return true;
}

static json load_config_unlocked(MtimeMap* out_snapshot = nullptr) {
    MtimeMap current = snapshot_mtimes();

    if (g_cache && snapshots_equal(g_cache->snapshot, current)) {
        if (out_snapshot)
            *out_snapshot = current;
        return g_cache->config;
    }

    json merged = json::object();
    for (auto& [path, mtime] : current) {
        if (!mtime)
            continue;
        json layer = nebula::json_io::load_object(path);
        if (!layer.is_object())
            continue;
        merged = merge_configs(merged, layer);
    }
    // Agent settings live on the agent profile (agents/default.md for Default);
    // leftovers in config.json are reported, never read.
    for (const auto* key : agent_setting_keys())
        merged.erase(key);

    if (out_snapshot)
        *out_snapshot = current;
    g_cache = ConfigCache{merged, std::move(current)};
    return merged;
}

// ---- Public API ----

json load_config() {
    std::lock_guard<std::mutex> lock(g_cache_mutex);
    return load_config_unlocked();
}

void invalidate_config_cache() {
    std::lock_guard<std::mutex> lock(g_cache_mutex);
    g_cache.reset();
}

void save_config(const json& cfg) {
    std::lock_guard<std::mutex> lock(g_cache_mutex);
    nebula::persistence::FileLock transaction(global_config_path());
    if (!nebula::json_io::atomic_write_json(global_config_path(), cfg))
        throw std::runtime_error("failed to save configuration");
    g_cache.reset();
}

void update_config(const std::function<void(json&)>& mutate) {
    std::lock_guard<std::mutex> lock(g_cache_mutex);
    nebula::persistence::FileLock transaction(global_config_path());
    // Read the writable layer after acquiring the process lock. A merged or
    // cached snapshot can erase another writer or copy project overrides into
    // the global configuration.
    json cfg = nebula::json_io::load_object(global_config_path());
    mutate(cfg);
    if (!nebula::json_io::atomic_write_json(global_config_path(), cfg))
        throw std::runtime_error("failed to update configuration");
    g_cache.reset();
}

std::string config_value_source(const std::string& key) {
    std::lock_guard<std::mutex> lock(g_cache_mutex);
    std::string source;
    for (const auto& path : find_config_paths())
        if (nebula::json_io::load_object(path).contains(key))
            source = path;
    return source;
}

static std::string env_or(const char* var, const std::string& fallback) {
    const char* val = std::getenv(var);
    return (val && *val) ? std::string(val) : fallback;
}

std::string config_get_url() {
    return env_or("NUBOLS_URL", load_config().value("url", "http://localhost:8000/agent"));
}

const std::vector<const char*>& agent_setting_keys() {
    static const std::vector<const char*> keys = {"model",    "reasoning_effort", "security_mode",
                                                  "thinking", "temperature",      "max_tokens"};
    return keys;
}

std::vector<std::pair<std::string, std::string>> config_leftover_agent_settings() {
    std::vector<std::pair<std::string, std::string>> leftovers;
    for (const auto& path : find_config_paths()) {
        const json layer = nebula::json_io::load_object(path);
        if (layer.is_object())
            for (const auto* key : agent_setting_keys())
                if (layer.contains(key))
                    leftovers.emplace_back(path, key);
        const auto old_profile = fs::path(path).parent_path() / "default-agent.md";
        std::error_code ec;
        if (fs::exists(old_profile, ec))
            leftovers.emplace_back(old_profile.string(), "");
    }
    return leftovers;
}

std::string config_leftover_agent_settings_message() {
    const auto leftovers = config_leftover_agent_settings();
    if (leftovers.empty())
        return "";
    std::string fields, files;
    for (const auto& [path, key] : leftovers) {
        if (key.empty())
            files += (files.empty() ? "" : ", ") + path;
        else
            fields += (fields.empty() ? "" : ", ") + path + " \"" + key + "\"";
    }
    std::string message;
    if (!fields.empty())
        message = "Ignored agent settings in config.json: " + fields +
                  ". Model, reasoning effort, security mode and generation settings now live on the agent; set them on "
                  "the Default agent (" +
                  nebula_dir() + "/agents/default.md, /models, /effort or /config) and remove them from config.json.";
    if (!files.empty())
        message += std::string(message.empty() ? "" : " ") + "Ignored " + files +
                   ": the Default agent is now agents/default.md; move its contents there and delete the old file.";
    return message;
}

static std::string expand_env_reference(const std::string& value) {
    std::string key = value;
    // Allow "$VAR" references in the config value itself.
    if (!key.empty() && key[0] == '$') {
        const char* v = std::getenv(key.substr(1).c_str());
        return v ? v : "";
    }
    return key;
}

// Credential precedence is the same for every provider (docs/environment.md):
// an explicit in-app sign-in (/auth or the settings UI) > the provider's
// environment variable > a mounted key file > the config file. The generic
// NUBOLS_API_KEY and config api_key apply only when no provider source is set.
ApiKeyResolution resolve_api_key(const std::string& provider) {
    json cfg = load_config();
    auto from_config = [](const std::string& value, std::string source) {
        return ApiKeyResolution{expand_env_reference(value), std::move(source)};
    };
    if (provider == "opencode-go") {
        if (auto member_key = opencode_api_key(); !member_key.empty())
            return {member_key, "saved with /auth"};
        if (auto key = env_or("NUBOLS_OPENCODE_GO_API_KEY", ""); !key.empty())
            return from_config(key, "NUBOLS_OPENCODE_GO_API_KEY");
        if (const char* key_file = std::getenv("NUBOLS_OPENCODE_GO_KEY_FILE")) {
            if (auto org_key = opencode_read_key_file(key_file); !org_key.empty())
                return {org_key, "NUBOLS_OPENCODE_GO_KEY_FILE"};
        }
        if (auto key = cfg.value("opencode_go_api_key", ""); !key.empty())
            return from_config(key, "configuration (opencode_go_api_key)");
    }
    if (provider == "openrouter") {
        if (auto stored = stored_api_key("openrouter"); !stored.empty())
            return {stored, "saved with /auth"};
        if (auto env = env_or("NUBOLS_OPENROUTER_API_KEY", ""); !env.empty())
            return {env, "NUBOLS_OPENROUTER_API_KEY"};
    }
    const std::vector<const char*> provider_env =
        provider == "azure"            ? std::vector<const char*>{"AZURE_OPENAI_AUTH_TOKEN", "AZURE_OPENAI_API_KEY"}
        : provider == "google-vertex"  ? std::vector<const char*>{"GOOGLE_VERTEX_ACCESS_TOKEN"}
        : provider == "amazon-bedrock" ? std::vector<const char*>{"AWS_BEARER_TOKEN_BEDROCK"}
                                       : std::vector<const char*>{};
    for (const char* name : provider_env)
        if (auto value = env_or(name, ""); !value.empty())
            return {value, name};
    if (cfg.contains("providers") && cfg["providers"].is_object()) {
        const json& providers = cfg["providers"];
        if (providers.contains(provider) && providers[provider].is_object()) {
            const std::string provider_key = providers[provider].value("api_key", "");
            if (!provider_key.empty())
                return from_config(provider_key, "configuration (providers." + provider + ".api_key)");
        }
    }
    // These providers never fall back to the generic key: a cloud credential,
    // or a key that should not reach OpenRouter or a local Ollama server.
    if (provider == "azure" || provider == "google-vertex" || provider == "amazon-bedrock" || provider == "openrouter" ||
        provider == "ollama")
        return {};
    if (auto env = env_or("NUBOLS_API_KEY", ""); !env.empty())
        return from_config(env, "NUBOLS_API_KEY");
    if (auto key = cfg.value("api_key", ""); !key.empty())
        return from_config(key, "configuration (api_key)");
    return {};
}

std::string saved_key_source(const std::string& id) {
    const bool firecrawl = id == "firecrawl";
    const auto active = firecrawl ? firecrawl_api_key() : config_get_api_key(id);
    if (active.empty())
        return {};
    const auto stored = firecrawl ? firecrawl_stored_api_key() : id == "opencode-go" ? opencode_api_key() : stored_api_key(id);
    if (!stored.empty())
        return "saved with /auth";
    const std::string variable = firecrawl             ? "NUBOLS_FIRECRAWL_API_KEY"
                                 : id == "opencode-go" ? "NUBOLS_OPENCODE_GO_API_KEY"
                                                       : "NUBOLS_OPENROUTER_API_KEY";
    if (!env_or(variable.c_str(), "").empty())
        return "from " + variable;
    if (id == "opencode-go" && std::getenv("NUBOLS_OPENCODE_GO_KEY_FILE"))
        return "from NUBOLS_OPENCODE_GO_KEY_FILE or configuration";
    return "from configuration";
}

std::string config_get_api_key(const std::string& provider) {
    return resolve_api_key(provider).key;
}

std::string config_get_api_key() {
    return config_get_api_key(load_config().value("provider", ""));
}

std::string config_get_protocol() {
    return load_config().value("protocol", "");
}
