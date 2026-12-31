#include "runtime/configuration/capabilities.hpp"
#include "config/builtin_agents.hpp"
#include "config/frontmatter.hpp"
#include "platform/fs.hpp"
#include "runtime/execution/run_context.hpp"
#include "runtime/paths.hpp"
#include "runtime/wsl_side.hpp"
#include "util/crypto.hpp"
#include <algorithm>
#include <array>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <set>
#include <sstream>

namespace nebula::runtime {
namespace fs = std::filesystem;
namespace {
struct File {
    std::string kind, name, path, scope;
    nebula::platform::FileStamp stamp;
    bool settled; // an edit since would show in the stamp
    std::array<unsigned char, nebula::util::kSha256DigestLength> fingerprint;
    std::string content;
    bool operator==(const File& other) const {
        return kind == other.kind && name == other.name && path == other.path && stamp == other.stamp && scope == other.scope &&
               fingerprint == other.fingerprint;
    }
};
std::string read(const std::string& path) {
    std::ifstream file(path);
    if (!file)
        throw std::runtime_error("cannot read file");
    std::ostringstream content;
    content << file.rdbuf();
    if (file.bad())
        throw std::runtime_error("failed reading file");
    return content.str();
}
void load(File& file) {
    file.content = read(file.path);
    nebula::util::sha256(file.content.data(), file.content.size(), file.fingerprint.data());
}
// Supported frontmatter uses single-line scalars, not a general YAML parser.
bool scalar(std::string value, std::string& out, std::string& error) {
    value = frontmatter::trim(value);
    if (value.empty() || value == "|" || value == ">" || value.front() == '[' || value.front() == '{') {
        error = "must be a nonempty single-line string";
        return false;
    }
    if (value.front() != '\"' && value.front() != '\'') {
        const auto comment = value.find(" #");
        out = frontmatter::trim(value.substr(0, comment));
        return !out.empty();
    }
    const char quote = value.front();
    out.clear();
    for (size_t i = 1; i < value.size(); ++i) {
        char ch = value[i];
        if (ch == quote) {
            if (quote == '\'' && i + 1 < value.size() && value[i + 1] == quote) {
                out += quote;
                ++i;
                continue;
            }
            const auto trailing = frontmatter::trim(value.substr(i + 1));
            if (!trailing.empty() && trailing.front() != '#') {
                error = "unexpected text after quoted string";
                return false;
            }
            if (out.empty()) {
                error = "must be a nonempty single-line string";
                return false;
            }
            return true;
        }
        if (quote == '\"' && ch == '\\') {
            if (++i == value.size())
                break;
            ch = value[i];
            if (ch != '\"' && ch != '\\') {
                error = "only escaped quotes and backslashes are supported";
                return false;
            }
        }
        out += ch;
    }
    error = "unterminated quoted string";
    return false;
}
bool skill(const File& file, const std::string& content, SkillDef& out, std::vector<CapabilityDiagnostic>& errors) {
    auto split = frontmatter::split_frontmatter(content);
    auto fail = [&](size_t line, const std::string& message) {
        errors.push_back({file.path, message, line});
        return false;
    };
    if (!split.has_fm)
        return fail(1, "expected frontmatter enclosed by --- lines");
    std::istringstream lines(split.fm);
    std::string line;
    size_t number = 1;
    std::map<std::string, std::string> fields;
    while (std::getline(lines, line)) {
        ++number;
        auto text = frontmatter::trim(line);
        if (text.empty() || text.front() == '#')
            continue;
        auto colon = text.find(':');
        if (colon == std::string::npos)
            return fail(number, "expected key: value in frontmatter");
        auto key = frontmatter::trim(text.substr(0, colon));
        if (key != "name" && key != "description")
            continue;
        if (fields.count(key))
            return fail(number, "duplicate field: " + key);
        if (frontmatter::indent_of(line) != 0)
            return fail(number, key + " must be a top-level field");
        std::string value, error;
        if (!scalar(text.substr(colon + 1), value, error))
            return fail(number, key + ": " + error);
        fields[key] = std::move(value);
    }
    if (!fields.count("name") || !fields.count("description"))
        return fail(2, "name and description are required");
    auto name = fields["name"];
    if (name.find_first_of("/\\\r\n\t ") != std::string::npos || name == "." || name == "..")
        return fail(2, "name must be a single identifier without spaces or path separators");
    out = {name, fields["description"], split.body, file.path};
    return true;
}
// Command files take optional single-line frontmatter fields; the body is the template.
bool command(const File& file, const std::string& content, ExtCommand& out, std::vector<CapabilityDiagnostic>& errors) {
    auto split = frontmatter::split_frontmatter(content);
    out = {file.name, file.path, "", "", "", std::nullopt, split.has_fm ? split.body : content};
    std::istringstream lines(split.has_fm ? split.fm : "");
    std::string line;
    size_t number = 1;
    while (std::getline(lines, line)) {
        ++number;
        auto text = frontmatter::trim(line);
        if (text.empty() || text.front() == '#')
            continue;
        const auto colon = text.find(':');
        if (colon == std::string::npos) {
            errors.push_back({file.path, "expected key: value in frontmatter", number});
            return false;
        }
        const auto key = frontmatter::trim(text.substr(0, colon));
        std::string value, error;
        if (!scalar(text.substr(colon + 1), value, error)) {
            errors.push_back({file.path, key + ": " + error, number});
            return false;
        }
        if (key == "description")
            out.description = value;
        else if (key == "agent")
            out.agent = value;
        else if (key == "model")
            out.model = value;
        else if (key == "subagent" || key == "subtask") { // subtask: OpenCode's former name
            if (value != "true" && value != "false") {
                errors.push_back({file.path, key + " must be true or false", number});
                return false;
            }
            if (key == "subagent" || !out.subagent)
                out.subagent = value == "true";
        } else if (key == "template") {
            errors.push_back({file.path, "write the template as the file body, not a template: field", number});
            return false;
        }
    }
    if (frontmatter::trim(out.prompt).empty()) {
        errors.push_back({file.path, "command template is empty", number});
        return false;
    }
    return true;
}
struct Cached {
    std::vector<File> files;
    std::shared_ptr<const CapabilitySnapshot> snapshot;
    ReadTime read_at;
};
std::mutex cache_mutex;
std::map<std::string, Cached> cache;
std::uint64_t next_revision = 0;
} // namespace
std::shared_ptr<const CapabilitySnapshot> capabilities(const std::string& cwd) {
    const auto resolved = capability_cwd(cwd);
    std::lock_guard<std::mutex> guard(cache_mutex);
    if (const auto last = cache.find(resolved); last != cache.end() && still_fresh(last->second.read_at))
        return last->second.snapshot;
    const auto read_at = std::chrono::steady_clock::now();
    std::vector<File> files;
    std::vector<CapabilityDiagnostic> errors;
    std::map<std::string, const File*> known;
    if (const auto last = cache.find(resolved); last != cache.end())
        for (const auto& file : last->second.files)
            known[file.path] = &file;
    auto add = [&](const fs::path& path, const std::string& kind, const std::string& name, const std::string& scope) {
        // One look at a file that is as it was read: its content is needed only
        // when something else changed.
        nebula::platform::FileStamp stamp;
        if (!nebula::platform::stat_file_stamp(path.string(), stamp))
            return;
        const auto same = known.find(path.string());
        if (same != known.end() && same->second->settled && same->second->stamp == stamp) {
            files.push_back({kind, name, path.string(), scope, stamp, true, same->second->fingerprint, {}});
            return;
        }
        std::error_code ec;
        if (!fs::is_regular_file(path, ec))
            return;
        File file{kind, name, path.string(), scope, stamp, false, {}, {}};
        // Filesystems can coalesce timestamps for rapid same-size edits, so a
        // file just written is read again. Hash definitions only, never sibling
        // skill assets.
        file.settled =
            std::chrono::system_clock::now() - std::chrono::system_clock::from_time_t(stamp.mtime_sec) > std::chrono::seconds(5);
        try {
            load(file);
        } catch (const std::exception& error) {
            errors.push_back({path.string(), error.what(), 0});
            return;
        }
        files.push_back(std::move(file));
    };
    for (const auto& dir : capability_directories(resolved)) {
        const auto scope = fs::path(dir) == fs::path(resolved) / ".nubols" ? "workspace" : "inherited";
        for (const auto& folder_name : {"skills", "agents", "rules", "commands"}) {
            const std::string kind = folder_name;
            fs::path folder = fs::path(dir) / folder_name;
            std::error_code ec;
            if (!fs::is_directory(folder, ec))
                continue;
            std::vector<fs::path> entries;
            std::set<fs::path> folders; // as the listing says, without a look at each
            for (fs::directory_iterator it(folder, ec), end; !ec && it != end; it.increment(ec)) {
                entries.push_back(it->path());
                std::error_code unknown;
                if (it->is_directory(unknown))
                    folders.insert(it->path());
            }
            if (ec)
                errors.push_back({folder.string(), ec.message(), 0});
            std::sort(entries.begin(), entries.end());
            for (const auto& path : entries) {
                if (std::string(kind) == "skills" && folders.count(path)) {
                    add(path / "SKILL.md", kind, path.filename().string(), scope);
                } else if (std::string(kind) == "commands") {
                    // Prompt commands are Markdown, also in subfolders (team/review.md is
                    // /team/review). Other files, such as scripts a command runs with
                    // !`script.sh`, are not commands.
                    auto add_command = [&](const fs::path& file, const std::string& name) {
                        if (file.extension() == ".md")
                            add(file, kind, name, scope);
                    };
                    if (folders.count(path)) {
                        for (fs::recursive_directory_iterator it(path, ec), end; !ec && it != end; it.increment(ec))
                            if (it->is_regular_file(ec)) {
                                auto relative = fs::relative(it->path(), folder, ec).replace_extension("").generic_string();
                                add_command(it->path(), relative);
                            }
                    } else
                        add_command(path, path.stem().string());
                } else if (path.extension() == ".md")
                    add(path, kind, path.stem().string(), scope);
            }
        }
        for (const auto& name : {"hooks.json", "mcp.json"})
            add(fs::path(dir) / name, "config", name, scope);
    }
    std::vector<fs::path> ancestors;
    for (auto p = fs::path(resolved); !wsl::out_of_reach(resolved); p = p.parent_path()) {
        ancestors.push_back(p);
        if (p == p.parent_path())
            break;
    }
    std::reverse(ancestors.begin(), ancestors.end());
    for (const auto& p : ancestors)
        add(p / "AGENTS.md", "project", (p / "AGENTS.md").string(), p.string());
    auto existing = cache.find(resolved);
    if (existing != cache.end() && existing->second.files == files && errors.empty()) {
        existing->second.read_at = read_at;
        for (std::size_t i = 0; i < files.size(); ++i)
            existing->second.files[i].settled = files[i].settled;
        return existing->second.snapshot;
    }
    for (auto& file : files)
        if (file.content.empty())
            try {
                load(file);
            } catch (const std::exception& error) {
                errors.push_back({file.path, error.what(), 0});
            }
    auto snapshot = std::make_shared<CapabilitySnapshot>();
    snapshot->cwd = resolved;
    snapshot->revision = ++next_revision;
    snapshot->diagnostics = std::move(errors);
    std::map<std::pair<std::string, std::string>, CapabilitySource> sources;
    for (const auto& file : files) {
        auto name = file.name;
        try {
            if (file.kind == "skills") {
                SkillDef def;
                if (!skill(file, file.content, def, snapshot->diagnostics))
                    continue;
                name = def.name;
                snapshot->skills[name] = std::move(def);
            } else if (file.kind == "agents") {
                auto def = parse_agent_md(file.content);
                def.name = name;
                def.source_file = file.path;
                def.source_revision.assign(reinterpret_cast<const char*>(file.fingerprint.data()), file.fingerprint.size());
                snapshot->agents[name] = std::move(def);
            } else if (file.kind == "config" && file.name == "hooks.json") {
                const auto config = nebula::Json::parse(file.content);
                if (!config.is_object())
                    throw std::runtime_error("hooks config must be an object");
                if (config.contains("port") && (!config["port"].is_number_integer() || config["port"].get<long long>() < 1 ||
                                                config["port"].get<long long>() > 65535))
                    throw std::runtime_error("hooks port must be an integer from 1 to 65535");
                if (config.contains("telegram_token") && !config["telegram_token"].is_string())
                    throw std::runtime_error("telegram_token must be a string");
                if (config.contains("hooks") && !config["hooks"].is_array())
                    throw std::runtime_error("hooks must be an array");
                if (config.contains("port"))
                    snapshot->hooks.port = config["port"].get<int>();
                if (config.contains("telegram_token"))
                    snapshot->hooks.telegram_token = config["telegram_token"].get<std::string>();
                if (config.contains("hooks")) {
                    size_t index = 0;
                    for (const auto& item : config["hooks"]) {
                        ++index;
                        try {
                            auto hook = parse_hook_definition(item);
                            const auto identity = hook.name.empty() ? file.path + "#" + std::to_string(index) : hook.name;
                            const auto definition = item.dump();
                            std::array<unsigned char, nebula::util::kSha256DigestLength> revision{};
                            nebula::util::sha256(definition.data(), definition.size(), revision.data());
                            hook.source_file = file.path;
                            hook.source_id = file.path + "#" + identity +
                                             std::string(reinterpret_cast<const char*>(revision.data()), revision.size());
                            hook.cwd = resolved;
                            if (hook.event == "file" && fs::path(hook.watch_path).is_relative())
                                hook.source_id += resolved;
                            auto key = std::make_pair(std::string("hooks"), identity);
                            CapabilitySource source{"hooks", hook.name, file.path, file.scope, {}};
                            if (const auto previous = sources.find(key); previous != sources.end()) {
                                source.overridden = previous->second.overridden;
                                source.overridden.push_back(previous->second.path);
                            }
                            if (!hook.name.empty()) {
                                auto& hooks = snapshot->hooks.hooks;
                                hooks.erase(std::remove_if(hooks.begin(), hooks.end(),
                                                           [&](const auto& old) {
                                                               return old.name == hook.name;
                                                           }),
                                            hooks.end());
                            }
                            snapshot->raw_hooks[identity] = item;
                            snapshot->hooks.hooks.push_back(std::move(hook));
                            sources[key] = std::move(source);
                        } catch (const std::exception& error) {
                            snapshot->diagnostics.push_back({file.path, "hook #" + std::to_string(index) + ": " + error.what(), 0});
                        }
                    }
                }
            } else if (file.kind == "config" && file.name == "mcp.json") {
                const auto config = nebula::Json::parse(file.content);
                if (!config.is_object())
                    throw std::runtime_error("MCP config must be an object");
                if (config.contains("excluded")) {
                    if (!config["excluded"].is_array())
                        throw std::runtime_error("MCP excluded must be an array of names");
                    for (const auto& item : config["excluded"]) {
                        if (!item.is_string())
                            throw std::runtime_error("MCP excluded must contain strings");
                        snapshot->excluded_mcps.push_back(item.get<std::string>());
                    }
                }
                if (config.contains("servers")) {
                    if (!config["servers"].is_array())
                        throw std::runtime_error("MCP servers must be an array");
                    for (const auto& server : config["servers"]) {
                        if (!server.is_object() || !server.contains("name") || !server["name"].is_string()) {
                            snapshot->diagnostics.push_back({file.path, "MCP server needs a string name", 0});
                            continue;
                        }
                        const auto server_name = server["name"].get<std::string>();
                        auto invalid = [&] {
                            snapshot->diagnostics.push_back(
                                {file.path,
                                 "Invalid MCP server '" + server_name +
                                     "': expected URL or nonempty command, with string arguments/headers/environment",
                                 0});
                        };
                        const bool valid = valid_mcp_definition(server);
                        if (!valid) {
                            invalid();
                            continue;
                        }
                        snapshot->mcp_servers[server_name] = server;
                        auto& source = sources[{"mcps", server_name}];
                        if (!source.path.empty())
                            source.overridden.push_back(source.path);
                        source.kind = "mcps";
                        source.name = server_name;
                        source.path = file.path;
                        source.scope = file.scope;
                    }
                }
            } else if (file.kind == "project") {
                snapshot->rules.push_back(
                    {{file.kind, "AGENTS.md", file.path, file.scope, {}},
                     file.content,
                     std::string(reinterpret_cast<const char*>(file.fingerprint.data()), file.fingerprint.size())});
            } else if (file.kind == "rules")
                snapshot->rule_texts[name] = file.content;
            else if (file.kind == "commands") {
                ExtCommand parsed;
                if (!command(file, file.content, parsed, snapshot->diagnostics))
                    continue;
                snapshot->commands[name] = std::move(parsed);
            }
            auto key = std::make_pair(file.kind, name);
            auto previous = sources.find(key);
            CapabilitySource source{file.kind, name, file.path, file.scope, {}};
            if (previous != sources.end()) {
                source.overridden = previous->second.overridden;
                source.overridden.push_back(previous->second.path);
            }
            sources[key] = std::move(source);
        } catch (const std::exception& error) {
            snapshot->diagnostics.push_back({file.path, error.what(), 0});
        }
    }
    // Surviving rule files retain outer-to-inner, then filename order.
    for (const auto& file : files) {
        if (file.kind != "rules")
            continue;
        auto winner = sources.find({file.kind, file.name});
        if (winner != sources.end() && winner->second.path == file.path)
            snapshot->rules.push_back({winner->second, snapshot->rule_texts.at(file.name)});
    }
    // Default is an ordinary profile file (agents/default.md, innermost wins as
    // a whole) with a built-in fallback. It stays out of the named-agent map:
    // omitted selectors keep the ordinary catalog instead of meaning "none".
    if (const auto found = snapshot->agents.find("default"); found != snapshot->agents.end()) {
        snapshot->default_agent = std::move(found->second);
        snapshot->default_agent->name = "Default";
        snapshot->agents.erase(found);
    } else {
        snapshot->default_agent = bundled_default();
        sources[{"agents", "default"}] = {"agents", "default", "bundled:default", "bundled", {}};
    }
    if (!snapshot->agents.count("configurer")) {
        snapshot->agents.emplace("configurer", bundled_configurer());
        sources[{"agents", "configurer"}] = {"agents", "configurer", "bundled:configurer", "bundled", {}};
    }
    for (auto& entry : sources)
        snapshot->sources.push_back(std::move(entry.second));
    // Bound retained catalogs; in-flight readers keep evicted snapshots alive.
    if (cache.size() >= 16 && existing == cache.end())
        cache.erase(cache.begin());
    for (auto& file : files)
        std::string{}.swap(file.content);
    cache[resolved] = {std::move(files), snapshot, read_at};
    return snapshot;
}
bool validate_skill_content(const std::string& path, const std::string& content, SkillDef& out,
                            std::vector<CapabilityDiagnostic>& diagnostics) {
    File file{};
    file.path = path;
    return skill(file, content, out, diagnostics);
}
bool valid_mcp_definition(const nebula::Json& server) {
    if (!server.is_object() || !server.contains("name") || !server["name"].is_string())
        return false;
    const auto server_name = server["name"].get<std::string>();
    bool valid = !server_name.empty() && server_name.find('/') == std::string::npos;
    valid = valid && ((server.contains("url") && server["url"].is_string() && !server["url"].get<std::string>().empty()) ||
                      (server.contains("command") && server["command"].is_array() && !server["command"].empty()));
    if (server.contains("command")) {
        if (!server["command"].is_array())
            valid = false;
        else
            for (const auto& arg : server["command"])
                if (!arg.is_string())
                    valid = false;
    }
    for (const auto& field : {"headers", "env"})
        if (server.contains(field)) {
            if (!server[field].is_object())
                valid = false;
            else
                for (const auto& value : server[field])
                    if (!value.is_string())
                        valid = false;
        }
    for (const auto& field : {"include", "exclude"})
        if (server.contains(field)) {
            if (!server[field].is_array())
                valid = false;
            else
                for (const auto& value : server[field])
                    if (!value.is_string())
                        valid = false;
        }
    if (server.contains("description") && !server["description"].is_string())
        valid = false;
    if (server.contains("oauth") && !server["oauth"].is_object())
        valid = false;
    return valid;
}

} // namespace nebula::runtime
