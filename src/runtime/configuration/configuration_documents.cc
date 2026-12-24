#include "runtime/configuration/configuration_documents.hpp"
#include "config/builtin_agents.hpp"
#include "config/config.hpp"
#include "config/mcp.hpp"
#include "platform/fs.hpp"
#include "runtime/configuration/capabilities.hpp"
#include "runtime/configuration/configuration.hpp"
#include "session/session.hpp"
#include "session/session_manager.hpp"
#include "util/crypto.hpp"
#include "util/file_lock.hpp"
#include "util/json_io.hpp"
#include <algorithm>
#include <array>
#include <cctype>
#include <filesystem>
#include <set>
#include <vector>

namespace nebula::runtime {
namespace {
namespace fs = std::filesystem;
constexpr size_t max_document_bytes = 4 * 1024 * 1024;
std::string revision(const std::string& content) {
    std::array<unsigned char, nebula::util::kSha256DigestLength> digest{};
    nebula::util::sha256(content.data(), content.size(), digest.data());
    static const char hex[] = "0123456789abcdef";
    std::string result;
    for (auto byte : digest) {
        result += hex[byte >> 4];
        result += hex[byte & 15];
    }
    return result;
}
fs::path target(const std::string& kind, const std::string& name, const std::string& cwd) {
    if (name.empty() || name == "." || name == "..")
        throw DocumentError(DocumentFailure::Invalid, "Invalid configuration name");
    for (unsigned char ch : name)
        if (!((ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') || (ch >= '0' && ch <= '9') || ch == '-' || ch == '_' || ch == '.'))
            throw DocumentError(DocumentFailure::Invalid, "Invalid configuration name");
    const auto dirs = capability_directories(cwd);
    const fs::path root = fs::weakly_canonical(dirs.back());
    fs::path path;
    if (kind == "agents")
        path = root / "agents" / ((name == "Default" ? std::string("default") : name) + ".md");
    else if (kind == "rules")
        path = root / "rules" / (name + ".md");
    else if (kind == "commands")
        path = root / "commands" / (name + ".md");
    else if (kind == "hooks")
        path = root / "hooks.json";
    else if (kind == "mcps")
        path = root / "mcp.json";
    else if (kind == "skills") {
        path = root / "skills" / (name + ".md");
        const auto packaged = root / "skills" / name / "SKILL.md";
        if (fs::exists(packaged))
            path = packaged;
    } else
        throw DocumentError(DocumentFailure::Invalid, "Unsupported configuration document kind");
    if (kind == "agents") {
        // A fresh home may have no agents/ folder yet (Default's first save).
        std::error_code ec;
        fs::create_directories(path.parent_path(), ec);
    }
    const auto parent = fs::weakly_canonical(path.parent_path());
    const auto relative = parent.lexically_relative(root);
    if (relative.empty() || *relative.begin() == "..")
        throw DocumentError(DocumentFailure::Invalid, "Configuration path escapes its directory");
    return parent / path.filename();
}
ConfigurationDocument read(const fs::path& path) {
    ConfigurationDocument result{"", "missing", path.string(), false};
    const auto status = nebula::platform::read_regular_file(path, max_document_bytes, result.content);
    if (status == nebula::platform::RegularReadResult::Missing)
        return result;
    if (status == nebula::platform::RegularReadResult::Invalid)
        throw DocumentError(DocumentFailure::Invalid, "Configuration document must be a regular file of at most 4 MiB");
    if (status != nebula::platform::RegularReadResult::Ok)
        throw DocumentError(DocumentFailure::Io, "Cannot read configuration document");
    result.exists = true;
    result.revision = revision(result.content);
    return result;
}
void write(const fs::path& path, const std::string& content, bool executable) {
    const bool ok = nebula::platform::atomic_write_file(
        path.string(),
        [&content](const std::function<bool(const char*, std::size_t)>& sink) {
            return sink(content.data(), content.size());
        },
        executable ? 0750 : 0600);
    if (!ok)
        throw DocumentError(DocumentFailure::Io, "Cannot save configuration document");
}
} // namespace
ConfigurationDocument read_configuration_document(const std::string& kind, const std::string& name, const std::string& cwd) {
    if (kind == "hooks" || kind == "mcps")
        throw DocumentError(DocumentFailure::Invalid, "Use the structured entry service for hooks and MCPs");
    return read(target(kind, name, cwd));
}
ConfigurationDocument save_configuration_document(const std::string& kind, const std::string& name, const std::string& content,
                                                  const std::string& expected_revision, const std::string& cwd) {
    if (kind == "hooks" || kind == "mcps")
        throw DocumentError(DocumentFailure::Invalid, "Use the structured entry service for hooks and MCPs");
    if (expected_revision.empty())
        throw DocumentError(DocumentFailure::Precondition, "expected_revision is required");
    if (content.empty() || content.size() > max_document_bytes)
        throw DocumentError(DocumentFailure::Invalid, "Content must contain between 1 byte and 4 MiB");
    const auto path = target(kind, name, cwd);
    if (kind == "skills") {
        SkillDef skill;
        std::vector<CapabilityDiagnostic> diagnostics;
        if (!validate_skill_content(path.string(), content, skill, diagnostics))
            throw DocumentError(DocumentFailure::Invalid, diagnostics.front().message);
        if (skill.name != name)
            throw DocumentError(DocumentFailure::Invalid, "Skill frontmatter name must match its configuration name");
    }
    // Parse before writing; parsing failures must leave disk and live profiles unchanged.
    std::optional<AgentDef> agent;
    if (kind == "agents")
        agent = parse_agent_md(content);
    persistence::FileLock lock(path.string());
    const auto current = read(path);
    if (current.revision != expected_revision)
        throw DocumentError(DocumentFailure::Conflict, "Configuration changed since it was loaded; reload before saving");
    const bool is_default = name == "Default" || name == "default";
    if (agent && is_default && agent->model) {
        // A newly chosen Default model routes like /models: record its endpoint.
        const auto previous = capabilities(cwd)->default_agent;
        if (!previous || previous->model != agent->model)
            (void)save_default_model_endpoint(*agent->model);
    }
    write(path, content, false);
    if (agent) {
        agent->name = is_default ? "Default" : name;
        agent->source_file = path.string();
        std::array<unsigned char, nebula::util::kSha256DigestLength> digest{};
        nebula::util::sha256(content.data(), content.size(), digest.data());
        agent->source_revision.assign(reinterpret_cast<const char*>(digest.data()), digest.size());
        SessionManager::instance().refresh_agent_profile(agent->name, *agent, is_default);
    }
    // Discovery uses fingerprints and returns a new immutable snapshot on change.
    (void)capabilities(cwd);
    return {content, revision(content), path.string(), true};
}
namespace {
// Chats that used a deleted agent go on with Default, unless another folder has one by that name.
void leave_agent(const std::string& name) {
    auto chats = list_chats();
    for (const auto& open : SessionManager::instance().list())
        if (std::find(chats.begin(), chats.end(), open) == chats.end())
            chats.push_back(open);
    for (const auto& chat : chats)
        if (load_session_agent(chat).first == name && !load_agent_file(name, load_session_cwd(chat)))
            (void)configure_session(chat, {{"agent", "default"}});
}
} // namespace

bool delete_configuration_document(const std::string& kind, const std::string& name, const std::string& expected_revision,
                                   const std::string& cwd) {
    if (kind == "hooks" || kind == "mcps")
        throw DocumentError(DocumentFailure::Invalid, "Use the structured entry service for hooks and MCPs");
    if (expected_revision.empty())
        throw DocumentError(DocumentFailure::Precondition, "expected_revision is required");
    std::string lower = name;
    std::transform(lower.begin(), lower.end(), lower.begin(), [](unsigned char ch) {
        return static_cast<char>(std::tolower(ch));
    });
    if (kind == "agents" && (lower == "default" || lower == "configurer"))
        throw DocumentError(DocumentFailure::Invalid, "Default and Configurer are built in and cannot be deleted");
    const auto path = target(kind, name, cwd);
    {
        persistence::FileLock lock(path.string());
        const auto current = read(path);
        if (current.revision != expected_revision)
            throw DocumentError(DocumentFailure::Conflict, "Configuration changed since it was loaded; reload before deleting");
        if (!current.exists)
            return false;
        std::error_code ec;
        if (!fs::remove(path, ec) || ec)
            throw DocumentError(DocumentFailure::Io, "Cannot delete configuration document");
    }
    (void)capabilities(cwd);
    if (kind == "agents")
        leave_agent(name);
    return true;
}

void update_default_agent(const std::function<void(AgentDef&)>& mutate, const std::string& cwd) {
    // Edit the file that currently supplies Default, so a project's own
    // agents/default.md keeps winning; else create the global one.
    const auto current_profile = capabilities(cwd)->default_agent;
    fs::path path = current_profile && current_profile->source_file.rfind("bundled:", 0) != 0 && !current_profile->source_file.empty()
                        ? fs::path(current_profile->source_file)
                        : fs::path(nebula_root()) / "agents" / "default.md";
    std::error_code ec;
    fs::create_directories(path.parent_path(), ec);
    std::string content;
    {
        persistence::FileLock lock(path.string());
        const auto current = read(path);
        auto agent = parse_agent_md(current.exists ? current.content : bundled_default_markdown());
        mutate(agent);
        content = serialize_agent_md(agent);
        write(path, content, false);
        agent.name = "Default";
        agent.source_file = path.string();
        std::array<unsigned char, nebula::util::kSha256DigestLength> digest{};
        nebula::util::sha256(content.data(), content.size(), digest.data());
        agent.source_revision.assign(reinterpret_cast<const char*>(digest.data()), digest.size());
        SessionManager::instance().refresh_agent_profile(agent.name, agent, true);
    }
    (void)capabilities(cwd);
}

namespace {
using json = nebula::Json;
const char* entries_key(const std::string& kind) {
    if (kind == "hooks")
        return "hooks";
    if (kind == "mcps")
        return "servers";
    throw DocumentError(DocumentFailure::Invalid, "Unsupported configuration entry kind");
}
json entry_document(const fs::path& path, const std::string& kind) {
    const auto raw = read(path);
    json doc = raw.exists ? json::parse(raw.content, nullptr, false) : json::object();
    if (!doc.is_object())
        throw DocumentError(DocumentFailure::Invalid, "Invalid existing configuration JSON; repair it before editing");
    const char* key = entries_key(kind);
    if (!doc.contains(key))
        doc[key] = json::array();
    if (!doc[key].is_array())
        throw DocumentError(DocumentFailure::Invalid, std::string(key) + " must be an array");
    std::set<std::string> names;
    for (const auto& item : doc[key]) {
        if (!item.is_object() || !item.contains("name") || !item["name"].is_string() ||
            !names.insert(item["name"].get<std::string>()).second)
            throw DocumentError(DocumentFailure::Invalid, "Configuration entries need unique string names");
    }
    if (kind == "mcps") {
        if (!doc.contains("excluded"))
            doc["excluded"] = json::array();
        if (!doc["excluded"].is_array())
            throw DocumentError(DocumentFailure::Invalid, "MCP excluded must be an array");
        for (const auto& item : doc["excluded"])
            if (!item.is_string())
                throw DocumentError(DocumentFailure::Invalid, "MCP excluded must contain strings");
    }
    if (kind == "hooks" && doc.contains("telegram_token") && !doc["telegram_token"].is_string())
        throw DocumentError(DocumentFailure::Invalid, "Telegram token must be a string");
    return doc;
}
ConfigurationEntry entry_snapshot(const json& doc, const std::string& kind, const std::string& name, const fs::path& path) {
    ConfigurationEntry result{json::object(), "missing", path.string(), false, ""};
    if (kind == "hooks")
        result.shared_revision = revision(doc.value("telegram_token", ""));
    for (const auto& item : doc[entries_key(kind)]) {
        if (item["name"] != name)
            continue;
        result.value = item;
        result.exists = true;
        if (kind == "mcps") {
            result.value["excluded_by_default"] =
                std::find(doc["excluded"].begin(), doc["excluded"].end(), json(name)) != doc["excluded"].end();
            result.value["transport"] = item.contains("url") ? "http" : "stdio";
        } else if (item.value("event", "") == "telegram")
            result.value["telegram_token"] = doc.value("telegram_token", "");
        result.revision = revision(result.value.dump());
        break;
    }
    return result;
}
void check_revision(const ConfigurationEntry& current, const std::string& expected) {
    if (expected.empty())
        throw DocumentError(DocumentFailure::Precondition, "expected_revision is required");
    if (current.revision != expected)
        throw DocumentError(DocumentFailure::Conflict, "Configuration changed since it was loaded; reload before editing");
}
void save_entry_document(const fs::path& path, const json& doc, const std::string& kind, const std::string& cwd) {
    if (doc.dump().size() > max_document_bytes)
        throw DocumentError(DocumentFailure::Invalid, "Configuration document exceeds 4 MiB");
    if (!nebula::json_io::atomic_write_json(path.string(), doc))
        throw DocumentError(DocumentFailure::Io, "Cannot save configuration document");
    (void)capabilities(cwd);
    if (kind == "mcps")
        init_mcp_catalog(cwd);
}
} // namespace
ConfigurationEntry read_configuration_entry(const std::string& kind, const std::string& name, const std::string& cwd) {
    (void)entries_key(kind);
    const auto path = target(kind, name, cwd);
    return entry_snapshot(entry_document(path, kind), kind, name, path);
}
ConfigurationEntry save_configuration_entry(const std::string& kind, const std::string& name, const nebula::Json& value,
                                            const std::string& expected_revision, const std::string& cwd) {
    (void)entries_key(kind);
    if (!value.is_object())
        throw DocumentError(DocumentFailure::Invalid, "Configuration entry must be an object");
    if (expected_revision.empty())
        throw DocumentError(DocumentFailure::Precondition, "expected_revision is required");
    const auto path = target(kind, name, cwd);
    persistence::FileLock lock(path.string());
    auto doc = entry_document(path, kind);
    const auto current = entry_snapshot(doc, kind, name, path);
    check_revision(current, expected_revision);
    // Patch the latest entry so omitted credentials/extension fields survive.
    json updated = current.exists ? current.value : json::object();
    updated.update(value);
    updated.erase("expected_revision");
    updated.erase("expected_shared_revision");
    updated["name"] = name;
    if (kind == "hooks") {
        try {
            (void)parse_hook_definition(updated);
        } catch (const std::exception& error) {
            throw DocumentError(DocumentFailure::Invalid, error.what());
        }
        if (value.contains("telegram_token")) {
            if (!value["telegram_token"].is_string())
                throw DocumentError(DocumentFailure::Invalid, "Telegram token must be a string");
            const auto token = value["telegram_token"].get<std::string>();
            // The token is shared by Telegram hooks. Protect it independently:
            // creating a different hook must not bypass another editor's update.
            if (!token.empty()) {
                const auto expected_shared = value.value("expected_shared_revision", "");
                if (expected_shared.empty())
                    throw DocumentError(DocumentFailure::Precondition,
                                        "expected_shared_revision is required when setting the shared Telegram token");
                if (expected_shared != current.shared_revision)
                    throw DocumentError(DocumentFailure::Conflict, "Shared Telegram configuration changed since it was loaded");
                doc["telegram_token"] = token;
            }
        }
        updated.erase("telegram_token");
    } else {
        const auto transport = updated.value("transport", "http");
        if (transport != "http" && transport != "stdio")
            throw DocumentError(DocumentFailure::Invalid, "MCP transport must be http or stdio");
        if (transport == "http")
            updated.erase("command");
        else
            updated.erase("url");
        if (!valid_mcp_definition(updated))
            throw DocumentError(DocumentFailure::Invalid,
                                "MCP needs a URL or nonempty command, with string arguments, headers and environment");
        if (updated.contains("excluded_by_default") && !updated["excluded_by_default"].is_boolean())
            throw DocumentError(DocumentFailure::Invalid, "excluded_by_default must be a boolean");
        const bool excluded = updated.value("excluded_by_default", false);
        auto& list = doc["excluded"];
        list.erase(std::remove(list.begin(), list.end(), json(name)), list.end());
        if (excluded)
            list.push_back(name);
        updated.erase("excluded_by_default");
        updated.erase("transport");
    }
    auto& entries = doc[entries_key(kind)];
    bool replaced = false;
    for (auto& item : entries)
        if (item["name"] == name) {
            item = updated;
            replaced = true;
            break;
        }
    if (!replaced)
        entries.push_back(updated);
    save_entry_document(path, doc, kind, cwd);
    return entry_snapshot(doc, kind, name, path);
}
bool delete_configuration_entry(const std::string& kind, const std::string& name, const std::string& expected_revision,
                                const std::string& cwd) {
    (void)entries_key(kind);
    if (expected_revision.empty())
        throw DocumentError(DocumentFailure::Precondition, "expected_revision is required");
    const auto path = target(kind, name, cwd);
    persistence::FileLock lock(path.string());
    auto doc = entry_document(path, kind);
    const auto current = entry_snapshot(doc, kind, name, path);
    check_revision(current, expected_revision);
    if (!current.exists)
        return false;
    auto& entries = doc[entries_key(kind)];
    entries.erase(std::remove_if(entries.begin(), entries.end(),
                                 [&](const json& item) {
                                     return item["name"] == name;
                                 }),
                  entries.end());
    if (kind == "mcps") {
        auto& list = doc["excluded"];
        list.erase(std::remove(list.begin(), list.end(), json(name)), list.end());
    }
    save_entry_document(path, doc, kind, cwd);
    return true;
}

namespace {
std::string configuration_file_kind(const fs::path& input) {
    const auto path = fs::absolute(input).lexically_normal();
    const auto global = fs::absolute(nebula_root()).lexically_normal();
    for (auto root = path.parent_path(); !root.empty(); root = root.parent_path()) {
        if (root.filename() == ".nubols" || root == global) {
            const auto relative = path.lexically_relative(root);
            std::vector<std::string> parts;
            for (const auto& part : relative)
                parts.push_back(part.string());
            if (parts.size() == 1) {
                if (parts[0] == "config.json")
                    return "config";
                if (parts[0] == "mcp.json")
                    return "mcps";
                if (parts[0] == "hooks.json")
                    return "hooks";
            }
            if (parts.size() == 2) {
                const auto ext = path.extension();
                if (parts[0] == "agents" && ext == ".md")
                    return "agents";
                if (parts[0] == "rules" && ext == ".md")
                    return "rules";
                if (parts[0] == "skills" && ext == ".md")
                    return "skills";
                if (parts[0] == "commands")
                    return "commands";
            }
            if (parts.size() == 3 && parts[0] == "skills" && parts[2] == "SKILL.md")
                return "skills";
            return "";
        }
        if (root == root.parent_path())
            break;
    }
    return "";
}
void validate_file_content(const fs::path& path, const std::string& kind, const std::string& content) {
    if (content.size() > max_document_bytes)
        throw DocumentError(DocumentFailure::Invalid, "Configuration document exceeds 4 MiB");
    if (kind == "agents") {
        (void)parse_agent_md(content);
        return;
    }
    if (kind == "skills") {
        SkillDef skill;
        std::vector<CapabilityDiagnostic> diagnostics;
        if (!validate_skill_content(path.string(), content, skill, diagnostics))
            throw DocumentError(DocumentFailure::Invalid, diagnostics.front().message);
        return;
    }
    if (kind != "config" && kind != "hooks" && kind != "mcps")
        return;
    const auto doc = json::parse(content, nullptr, false);
    if (!doc.is_object())
        throw DocumentError(DocumentFailure::Invalid, "Configuration JSON must be an object");
    if (kind == "config")
        return;
    const auto key = entries_key(kind);
    if (doc.contains(key)) {
        if (!doc[key].is_array())
            throw DocumentError(DocumentFailure::Invalid, std::string(key) + " must be an array");
        std::set<std::string> names;
        for (const auto& item : doc[key]) {
            if (!item.is_object() || !item.contains("name") || !item["name"].is_string() ||
                !names.insert(item["name"].get<std::string>()).second)
                throw DocumentError(DocumentFailure::Invalid, "Configuration entries need unique string names");
            if (kind == "mcps") {
                if (!valid_mcp_definition(item))
                    throw DocumentError(DocumentFailure::Invalid, "Invalid MCP definition");
            } else {
                try {
                    (void)parse_hook_definition(item);
                } catch (const std::exception& error) {
                    throw DocumentError(DocumentFailure::Invalid, error.what());
                }
            }
        }
    }
    if (kind == "hooks" && doc.contains("telegram_token") && !doc["telegram_token"].is_string())
        throw DocumentError(DocumentFailure::Invalid, "Telegram token must be a string");
    if (kind == "mcps" && doc.contains("excluded")) {
        if (!doc["excluded"].is_array())
            throw DocumentError(DocumentFailure::Invalid, "MCP excluded must be an array");
        for (const auto& item : doc["excluded"])
            if (!item.is_string())
                throw DocumentError(DocumentFailure::Invalid, "MCP excluded must contain strings");
    }
}
} // namespace
bool is_configuration_file(const std::string& path) {
    return !configuration_file_kind(path).empty();
}
bool commit_configuration_file(const std::string& raw_path, std::optional<std::string_view> before, const std::string& after,
                               const std::string& cwd) {
    const fs::path path = fs::absolute(raw_path).lexically_normal();
    const auto kind = configuration_file_kind(path);
    if (kind.empty())
        return false;
    validate_file_content(path, kind, after);
    {
        persistence::FileLock lock(path.string());
        const auto current = read(path);
        if (current.exists != before.has_value() || (before && std::string_view(current.content) != *before))
            throw DocumentError(DocumentFailure::Conflict, "Configuration changed since the tool read it; reread before editing");
        write(path, after, false);
    }
    // Do not acquire the config-cache mutex under a file lock: update_config
    // acquires them in the opposite order. Discovery reads the latest bytes.
    if (kind == "config")
        invalidate_config_cache();
    else {
        (void)capabilities(cwd);
        if (kind == "mcps")
            init_mcp_catalog(cwd);
    }
    return true;
}

} // namespace nebula::runtime
