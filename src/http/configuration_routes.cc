#include "http/configuration_routes.hpp"
#include "config/agent_md.hpp"
#include "config/hooks.hpp"
#include "config/mcp.hpp"
#include "config/skills.hpp"
#include "http/response.hpp"
#include "http/session_json.hpp"
#include "runtime/configuration/capabilities.hpp"
#include "runtime/configuration/configuration.hpp"
#include "runtime/configuration/configuration_documents.hpp"
#include "runtime/configuration/mcp_auth.hpp"
#include "runtime/configuration/tool_catalog.hpp"
#include "runtime/execution/run_context.hpp"
#include "session/session.hpp"
#include "session/session_manager.hpp"
#include <algorithm>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <map>
#include <optional>
#include <set>

namespace nebula::http {
namespace {
namespace fs = std::filesystem;
static std::string capability_chat_cwd(const std::string& chat) {
    if (chat.empty())
        return "";
    if (const auto session = SessionManager::instance().get(chat))
        return session->cwd;
    if (!chat_exists(chat))
        throw std::runtime_error("Session not found");
    return load_session_cwd(chat);
}
static std::string read_text_file(const fs::path& path);

// `folder` picks the project a rule belongs to: its own `.nubols/rules`, not
// the closest configured folder above it. Without it, the chat's folder counts.
static std::string document_cwd(const httplib::Request& req, bool create = false) {
    if (!req.has_param("folder"))
        return capability_chat_cwd(req.get_param_value("chat"));
    using nebula::runtime::DocumentError;
    using nebula::runtime::DocumentFailure;
    const fs::path folder = req.get_param_value("folder");
    std::error_code ec;
    if (req.matches[1] != "rules" || !folder.is_absolute() || !fs::is_directory(folder, ec))
        throw DocumentError(DocumentFailure::Invalid, "Choose an existing project folder for this rule");
    const auto rules = folder / ".nubols" / "rules";
    if (create)
        fs::create_directories(rules, ec);
    if (!fs::is_directory(rules, ec))
        throw DocumentError(create ? DocumentFailure::Io : DocumentFailure::Invalid,
                            create ? "Cannot create the project's rules folder" : "This project has no rules");
    return folder.string();
}

// The rules kept in the given projects, which the global catalog leaves out.
static void append_project_rules(json& rules, const httplib::Request& req) {
    for (size_t i = 0; i < req.get_param_value_count("folder"); ++i) {
        const std::string folder = req.get_param_value("folder", i);
        const auto dir = fs::path(folder) / ".nubols" / "rules";
        std::error_code ec;
        if (!fs::path(folder).is_absolute() || !fs::is_directory(dir, ec))
            continue;
        std::vector<fs::path> files;
        for (fs::directory_iterator it(dir, ec), end; !ec && it != end; it.increment(ec))
            if (it->path().extension() == ".md" && it->is_regular_file(ec))
                files.push_back(it->path());
        std::sort(files.begin(), files.end());
        for (const auto& file : files) {
            const bool listed = std::any_of(rules.begin(), rules.end(), [&](const auto& rule) {
                return rule.value("source", "") == file.string();
            });
            if (!listed)
                rules.push_back({{"name", file.stem().string()},
                                 {"content", read_text_file(file)},
                                 {"scope", "project"},
                                 {"source", file.string()},
                                 {"folder", folder}});
        }
    }
}

static json mcp_catalog_json(const std::string& cwd = "") {
    json result = json::array();
    const auto stats_snapshot = mcp_stats(cwd);
    for (const auto& [name, entry] : mcp_catalog(cwd)) {
        json item = {{"name", name},
                     {"description", entry.description},
                     {"transport", entry.config.contains("url") ? "http" : "stdio"},
                     {"excluded_by_default", entry.excluded_by_default},
                     {"loaded", is_mcp_server_loaded(name, cwd)},
                     {"generation", entry.generation},
                     {"state", "configured"}};
        for (const char* key : {"url", "command", "env", "headers", "include", "exclude"})
            if (entry.config.contains(key))
                item[key] = entry.config[key];
        auto stats = stats_snapshot.find(name);
        if (stats != stats_snapshot.end()) {
            item["tools"] = stats->second.tools;
            item["state"] = stats->second.state;
            if (!stats->second.error.empty())
                item["error"] = stats->second.error;
        }
        result.push_back(std::move(item));
    }
    return result;
}

static std::string read_text_file(const fs::path& path) {
    std::ifstream in(path, std::ios::binary);
    if (!in.is_open())
        return "";
    return std::string(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
}

static json file_capability_catalog(const std::string& kind) {
    const auto snapshot = nebula::runtime::capabilities();
    json out = json::array();
    for (const auto& source : snapshot->sources) {
        if (source.kind != kind)
            continue;
        out.push_back({{"name", source.name},
                       {"content", kind == "rules" ? snapshot->rule_texts.at(source.name) : read_text_file(source.path)},
                       {"scope", source.scope},
                       {"source", source.path},
                       {"overridden", source.overridden}});
    }
    return out;
}

static json capabilities_catalog_json(const std::string& cwd = "") {
    RunContext context = current_run_context() ? *current_run_context() : RunContext{};
    context.working_directory = nebula::runtime::capability_cwd(cwd);
    RunContextScope scope(std::move(context));
    const auto snapshot = nebula::runtime::capabilities();
    json diagnostics = json::array(), sources = json::array();
    for (const auto& error : snapshot->diagnostics)
        diagnostics.push_back({{"path", error.path}, {"line", error.line}, {"message", error.message}});
    for (const auto& source : snapshot->sources)
        sources.push_back({{"kind", source.kind},
                           {"name", source.name},
                           {"source", source.path},
                           {"scope", source.scope},
                           {"overridden", source.overridden}});
    json skills = json::array();
    for (const auto& [name, skill] : snapshot->skills) {
        std::string skill_scope;
        for (const auto& source : snapshot->sources)
            if (source.kind == "skills" && source.name == name)
                skill_scope = source.scope;
        skills.push_back({{"name", name},
                          {"description", skill.description},
                          {"content", skill.body},
                          {"source", skill.source},
                          {"directory", fs::path(skill.source).parent_path().string()},
                          {"scope", skill_scope}});
    }

    json hooks = json::array();
    HooksConfig hook_config = load_hooks();
    const auto& telegram_token_reference = snapshot->hooks.telegram_token;
    const auto& raw_hooks = snapshot->raw_hooks;
    for (const auto& hook : hook_config.hooks) {
        json item = {{"name", hook.name},
                     {"event", hook.event},
                     {"default", hook.default_session},
                     {"prompt", hook.prompt},
                     {"filter", hook.filter}};
        if (hook.event == "webhook")
            item["path"] = hook.path;
        if (hook.event == "cron") {
            item["every"] = hook.every;
            item["at"] = hook.at;
        }
        if (hook.event == "file")
            item["path"] = hook.watch_path;
        auto raw = raw_hooks.find(hook.name);
        if (raw != raw_hooks.end() && raw->second.contains("secret"))
            item["secret"] = raw->second["secret"];
        if (hook.event == "telegram" && !telegram_token_reference.empty())
            item["telegram_token"] = telegram_token_reference;
        hooks.push_back(std::move(item));
    }

    return {{"diagnostics", std::move(diagnostics)},
            {"sources", std::move(sources)},
            {"mcps", mcp_catalog_json()},
            {"skills", std::move(skills)},
            {"commands", file_capability_catalog("commands")},
            {"hooks", std::move(hooks)},
            {"rules", file_capability_catalog("rules")},
            {"tools", nebula::runtime::available_tools_json()}};
}

} // namespace

void setup_configuration_routes(httplib::Server& svr) {
    svr.Post(R"(/mcps/([^/]+)/auth)", [](const httplib::Request& req, httplib::Response& res) {
        set_cors(res);
        try {
            const auto body = json::parse(req.body);
            const auto cwd = capability_chat_cwd(body.value("chat", ""));
            const auto catalog = mcp_catalog(cwd);
            const auto server = catalog.find(req.matches[1]);
            if (server == catalog.end() || !server->second.config.contains("url")) {
                res.status = 404;
                res.set_content(R"({"error":"HTTP MCP server not found"})", "application/json");
                return;
            }
            res.set_content(nebula::runtime::begin_mcp_authorization(req.matches[1], server->second.config,
                                                                     body.at("redirect_uri").get<std::string>())
                                .dump(),
                            "application/json");
        } catch (const std::exception& error) {
            res.status = 400;
            res.set_content(json{{"error", error.what()}}.dump(), "application/json");
        }
    });
    svr.Post("/mcps/auth/callback", [](const httplib::Request& req, httplib::Response& res) {
        set_cors(res);
        try {
            const auto body = json::parse(req.body);
            if (body.contains("error")) {
                nebula::runtime::cancel_mcp_authorization(body.at("state"));
                res.set_content(R"({"status":"cancelled"})", "application/json");
                return;
            }
            const auto result = nebula::runtime::complete_mcp_authorization(body.at("state"), body.at("code"));
            if (body.value("connect", false))
                (void)ensure_mcp_server(result.at("server").get<std::string>());
            res.set_content(result.dump(), "application/json");
        } catch (const std::exception& error) {
            res.status = 400;
            res.set_content(json{{"error", error.what()}}.dump(), "application/json");
        }
    });

    // ── List available agent definitions ─────────────────────────────────────
    //
    // GET /agents
    // Returns every agent .md file found in the .nubols/agents/ hierarchy.
    // Each entry has: name, and optionally description, model.
    svr.Get("/configuration/defaults", [](const httplib::Request&, httplib::Response& res) {
        set_cors(res);
        res.set_content(nebula::runtime::configuration_defaults().dump(), "application/json");
    });
    svr.Patch("/configuration/defaults", [](const httplib::Request& req, httplib::Response& res) {
        set_cors(res);
        const auto body = json::parse(req.body, nullptr, false);
        const auto result = nebula::runtime::configure_defaults(body);
        if (result.contains("error"))
            res.status = 400;
        res.set_content(result.dump(), "application/json");
    });

    svr.Get("/agents", [](const httplib::Request&, httplib::Response& res) {
        set_cors(res);
        res.set_content(agents_index_json().dump(), "application/json");
    });

    // Neutral document editing API. A revision belongs to the exact returned
    // content, never to a separate catalogue read.
    auto document_error = [](httplib::Response& res, const nebula::runtime::DocumentError& error) {
        using Failure = nebula::runtime::DocumentFailure;
        res.status = error.failure == Failure::Conflict       ? 409
                     : error.failure == Failure::Precondition ? 428
                     : error.failure == Failure::Invalid      ? 400
                                                              : 500;
        res.set_content(json{{"error", error.what()}}.dump(), "application/json");
    };
    svr.Get(R"(/configuration/documents/(agents|skills|rules|commands)/([^/]+))", [document_error](const httplib::Request& req,
                                                                                                   httplib::Response& res) {
        set_cors(res);
        try {
            const auto doc = nebula::runtime::read_configuration_document(req.matches[1], req.matches[2], document_cwd(req));
            json result = {{"content", doc.content}, {"revision", doc.revision}, {"exists", doc.exists}, {"source", doc.path}};
            const std::string kind = req.matches[1];
            if (doc.exists && kind == "agents") {
                auto agent = parse_agent_md(doc.content);
                result["agent"] = agent_definition_json(agent, false);
                result["agent"]["name"] = std::string(req.matches[2]);
                result["agent"]["prompt"] = agent.prompt;
            } else if (doc.exists && kind == "skills") {
                SkillDef skill;
                std::vector<nebula::runtime::CapabilityDiagnostic> diagnostics;
                if (!nebula::runtime::validate_skill_content(doc.path, doc.content, skill, diagnostics))
                    throw nebula::runtime::DocumentError(nebula::runtime::DocumentFailure::Invalid, diagnostics.front().message);
                result["skill"] = {{"name", skill.name}, {"description", skill.description}, {"content", skill.body}};
            }
            res.set_content(result.dump(), "application/json");
        } catch (const nebula::runtime::DocumentError& error) {
            document_error(res, error);
        } catch (const std::exception& error) {
            res.status = 400;
            res.set_content(json{{"error", error.what()}}.dump(), "application/json");
        }
    });
    svr.Put(R"(/configuration/documents/(agents|skills|rules|commands)/([^/]+))",
            [document_error](const httplib::Request& req, httplib::Response& res) {
                set_cors(res);
                try {
                    const auto body = json::parse(req.body);
                    const auto doc =
                        nebula::runtime::save_configuration_document(req.matches[1], req.matches[2], body.value("content", ""),
                                                                     body.value("expected_revision", ""), document_cwd(req, true));
                    res.set_content(json{{"ok", true}, {"revision", doc.revision}, {"source", doc.path}}.dump(), "application/json");
                } catch (const nebula::runtime::DocumentError& error) {
                    document_error(res, error);
                } catch (const std::exception& error) {
                    res.status = 400;
                    res.set_content(json{{"error", error.what()}}.dump(), "application/json");
                }
            });

    svr.Get("/capabilities", [](const httplib::Request& req, httplib::Response& res) {
        set_cors(res);
        try {
            json catalog = capabilities_catalog_json(capability_chat_cwd(req.get_param_value("chat")));
            append_project_rules(catalog["rules"], req);
            res.set_content(catalog.dump(), "application/json");
        } catch (const std::exception& error) {
            res.status = 404;
            res.set_content(json{{"error", error.what()}}.dump(), "application/json");
        }
    });

    // The skills and MCP servers one chat uses. null returns a list to the
    // agent's own choice; an empty list turns everything off.
    svr.Put(R"(/chat/([^/]+)/capabilities)", [](const httplib::Request& req, httplib::Response& res) {
        set_cors(res);
        auto fail = [&](int code, const std::string& error) {
            res.status = code;
            res.set_content(json{{"error", error}}.dump(), "application/json");
        };
        const std::string chat = req.matches[1];
        if (!chat_exists(chat) && !(is_transient_chat(chat) && SessionManager::instance().get(chat)))
            return fail(404, "chat not found");
        const auto body = json::parse(req.body, nullptr, false);
        if (!body.is_object() || body.empty())
            return fail(400, "expected skills or mcps");
        const auto cwd = capability_chat_cwd(chat);
        std::map<std::string, std::optional<std::vector<std::string>>> changes;
        // Validate both lists before applying either one.
        for (const auto& [kind, value] : body.items()) {
            if (kind != "skills" && kind != "mcps")
                return fail(400, "unsupported capability: " + kind);
            auto& selected = changes[kind];
            if (value.is_null())
                continue;
            if (!value.is_array())
                return fail(400, kind + " must be a list of names or null");
            std::set<std::string> known;
            if (kind == "skills")
                for (const auto& [name, _] : all_skills(cwd))
                    known.insert(name);
            else
                for (const auto& [name, _] : mcp_catalog(cwd))
                    known.insert(name);
            selected.emplace();
            for (const auto& item : value) {
                if (!item.is_string() || !known.count(item.get<std::string>()))
                    return fail(400, "unknown name in " + kind + ": " + item.dump());
                if (std::find(selected->begin(), selected->end(), item.get<std::string>()) == selected->end())
                    selected->push_back(item);
            }
        }
        try {
            for (const auto& [kind, selected] : changes)
                nebula::runtime::configure_capability_selection(chat, kind, selected);
            res.set_content(session_state_json(chat).dump(), "application/json");
        } catch (const std::exception& error) {
            fail(500, error.what());
        }
    });

    svr.Put(R"(/capabilities/(skills|rules|commands)/([^/]+))", [document_error](const httplib::Request& req, httplib::Response& res) {
        set_cors(res);
        try {
            const auto body = json::parse(req.body);
            const auto doc =
                nebula::runtime::save_configuration_document(req.matches[1], req.matches[2], body.value("content", ""),
                                                             body.value("expected_revision", ""), document_cwd(req, true));
            res.set_content(
                json{{"ok", true}, {"name", std::string(req.matches[2])}, {"revision", doc.revision}, {"scope", "workspace"}}.dump(),
                "application/json");
        } catch (const nebula::runtime::DocumentError& error) {
            document_error(res, error);
        } catch (const std::exception& error) {
            res.status = 400;
            res.set_content(json{{"error", error.what()}}.dump(), "application/json");
        }
    });

    svr.Get(R"(/configuration/entries/(hooks|mcps)/([^/]+))", [document_error](const httplib::Request& req, httplib::Response& res) {
        set_cors(res);
        try {
            const auto entry = nebula::runtime::read_configuration_entry(req.matches[1], req.matches[2],
                                                                         capability_chat_cwd(req.get_param_value("chat")));
            res.set_content(json{{"value", entry.value},
                                 {"revision", entry.revision},
                                 {"exists", entry.exists},
                                 {"source", entry.path},
                                 {"shared_revision", entry.shared_revision}}
                                .dump(),
                            "application/json");
        } catch (const nebula::runtime::DocumentError& error) {
            document_error(res, error);
        } catch (const std::exception& error) {
            res.status = 400;
            res.set_content(json{{"error", error.what()}}.dump(), "application/json");
        }
    });
    svr.Put(R"(/capabilities/hooks/([^/]+))", [document_error](const httplib::Request& req, httplib::Response& res) {
        set_cors(res);
        try {
            const auto body = json::parse(req.body);
            const auto entry = nebula::runtime::save_configuration_entry(
                "hooks", req.matches[1], body, body.value("expected_revision", ""), capability_chat_cwd(req.get_param_value("chat")));
            res.status = body.value("expected_revision", "") == "missing" ? 201 : 200;
            res.set_content(
                json{{"ok", true}, {"name", std::string(req.matches[1])}, {"revision", entry.revision}, {"reload_required", true}}
                    .dump(),
                "application/json");
        } catch (const nebula::runtime::DocumentError& error) {
            document_error(res, error);
        } catch (const std::exception& error) {
            res.status = 400;
            res.set_content(json{{"error", error.what()}}.dump(), "application/json");
        }
    });
    svr.Delete(R"(/capabilities/(agents|skills|rules|commands|hooks|mcps)/([^/]+))",
               [document_error](const httplib::Request& req, httplib::Response& res) {
                   set_cors(res);
                   try {
                       const std::string kind = req.matches[1], name = req.matches[2];
                       const auto cwd = document_cwd(req);
                       const auto expected = req.get_header_value("If-Match");
                       const bool removed = kind == "hooks" || kind == "mcps"
                                                ? nebula::runtime::delete_configuration_entry(kind, name, expected, cwd)
                                                : nebula::runtime::delete_configuration_document(kind, name, expected, cwd);
                       if (!removed) {
                           res.status = 404;
                           res.set_content(json{{"error", "Workspace capability not found"}}.dump(), "application/json");
                           return;
                       }
                       res.set_content(json{{"ok", true}, {"name", name}}.dump(), "application/json");
                   } catch (const nebula::runtime::DocumentError& error) {
                       document_error(res, error);
                   } catch (const std::exception& error) {
                       res.status = 400;
                       res.set_content(json{{"error", error.what()}}.dump(), "application/json");
                   }
               });

    svr.Put(R"(/agents/([^/]+))", [document_error](const httplib::Request& req, httplib::Response& res) {
        set_cors(res);
        try {
            const auto body = json::parse(req.body);
            const auto doc = nebula::runtime::save_configuration_document("agents", req.matches[1], body.value("agent_md", ""),
                                                                          body.value("expected_revision", ""),
                                                                          capability_chat_cwd(req.get_param_value("chat")));
            res.status = 201;
            res.set_content(json{{"ok", true}, {"name", std::string(req.matches[1])}, {"revision", doc.revision}}.dump(),
                            "application/json");
        } catch (const nebula::runtime::DocumentError& error) {
            document_error(res, error);
        } catch (const std::exception& error) {
            res.status = 400;
            res.set_content(json{{"error", error.what()}}.dump(), "application/json");
        }
    });

    svr.Get("/mcps", [](const httplib::Request& req, httplib::Response& res) {
        set_cors(res);
        try {
            res.set_content(json{{"mcps", mcp_catalog_json(capability_chat_cwd(req.get_param_value("chat")))}}.dump(),
                            "application/json");
        } catch (const std::exception& error) {
            res.status = 404;
            res.set_content(json{{"error", error.what()}}.dump(), "application/json");
        }
    });

    svr.Post("/mcps", [document_error](const httplib::Request& req, httplib::Response& res) {
        set_cors(res);
        try {
            const auto body = json::parse(req.body);
            const auto name = body.value("name", "");
            const auto entry = nebula::runtime::save_configuration_entry("mcps", name, body, body.value("expected_revision", ""),
                                                                         capability_chat_cwd(req.get_param_value("chat")));
            res.status = body.value("expected_revision", "") == "missing" ? 201 : 200;
            res.set_content(json{{"ok", true}, {"name", name}, {"revision", entry.revision}}.dump(), "application/json");
        } catch (const nebula::runtime::DocumentError& error) {
            document_error(res, error);
        } catch (const std::exception& error) {
            res.status = 400;
            res.set_content(json{{"error", error.what()}}.dump(), "application/json");
        }
    });
}
} // namespace nebula::http
