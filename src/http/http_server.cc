#include "http/http_server.hpp"
#include "agent/subagent.hpp"
#include "auth/codex_auth.hpp"
#include "config/config.hpp"
#include "hooks/hooks_runner.hpp"
#include "http/agent_request.hpp"
#include "http/chat_file.hpp"
#include "http/chat_view_cache.hpp"
#include "http/configuration_routes.hpp"
#include "http/message_view.hpp"
#include "http/response.hpp"
#include "http/route_groups.hpp"
#include "http/session_json.hpp"
#include "http/sse_encoder.hpp"
#include "http/wsl_bridge.hpp"
#include "remote/added_providers.hpp"
#include "remote/antigravity_source.hpp"
#include "remote/claude_cli_source.hpp"
#include "remote/plan_limit_sources.hpp"
#include "remote/provider_discovery.hpp"
#include "runtime/configuration/commands.hpp"
#include "runtime/configuration/configuration.hpp"
#include "runtime/execution/hook_order.hpp"
#include "runtime/execution/run_service.hpp"
#include "runtime/execution/run_status_bus.hpp"
#include "runtime/execution/session_notices.hpp"
#include "runtime/execution/task_supervisor.hpp"
#include "runtime/execution/unread_chats.hpp"
#include "runtime/input_images.hpp"
#include "runtime/runtime_info.hpp"
#include "runtime/usage/plan_limits.hpp"
#include "runtime/usage/usage.hpp"
#include "session/chat_registry.hpp"
#include "session/chat_search.hpp"
#include "session/chat_title.hpp"
#include "session/pending_input.hpp"
#include "session/session_manager.hpp"
#include "tools/changes.hpp"
#include "tools/terminals.hpp"
#include "util/allocator.hpp"
#include "util/json_io.hpp"

#include <charconv>
#include <future>

// ── CORS ──────────────────────────────────────────────────────────────────────

using nebula::http::cancel_chat_turn;
using nebula::http::cancel_registered_runs;
using nebula::http::set_cors;

namespace {
json pending_preview(const json& entry) {
    if (entry.is_string())
        return {{"kind", "message"}, {"text", entry}};
    if (entry.is_object() && entry.contains("event") && entry.at("event").is_object()) {
        const auto& event = entry.at("event");
        const auto name = event.value("hook", "");
        const auto content = event.value("content", "");
        return {{"kind", "hook"}, {"text", "[hook] " + (name.empty() ? content.substr(0, content.find('\n')) : name)}};
    }
    if (entry.is_object() && entry.contains("text") && entry.at("text").is_string())
        return {{"kind", "message"}, {"text", entry.at("text")}};
    throw std::runtime_error("Invalid pending input");
}

void pending_input_route(const httplib::Request& req, httplib::Response& res) {
    set_cors(res);
    auto fail = [&](int code, const std::string& reason) {
        res.status = code;
        res.set_content(json{{"error", reason}}.dump(), "application/json");
    };
    std::string action, revision, message;
    if (req.method == "POST") {
        const auto body = json::parse(req.body, nullptr, false);
        if (!body.is_object() || !body.contains("action") || !body.at("action").is_string() || !body.contains("revision") ||
            !body.at("revision").is_string())
            return fail(400, "action and revision required");
        action = body.at("action");
        revision = body.at("revision");
        if (action == "append" && body.size() == 3 && body.contains("message") && body.at("message").is_string()) {
            message = body.at("message");
            // Do not allow a network writer to plant a future shell or slash command.
            if (message.empty() || message.front() == '!' || message.front() == '/' || message.find('\0') != std::string::npos)
                return fail(400, "expected plain message");
        } else if ((action != "restore" && action != "take") || body.size() != 2)
            return fail(400, "invalid pending action");
    }
    json items = json::array();
    json result = json::object();
    try {
        const auto snapshot = pending_input_snapshot(req.matches[1], [&](PendingInputSnapshot& state) {
            for (const auto& entry : state.entries)
                items.push_back(pending_preview(entry));
            if (action.empty())
                return false;
            if (state.revision != revision) {
                fail(409, "pending_conflict");
                return false;
            }
            if (action == "append") {
                state.entries.push_back(message);
                items.push_back(pending_preview(message));
                return true;
            }
            // Ctrl+Y restores the newest user message, skipping hooks. FIFO
            // consumption must never skip or remove a runtime event.
            size_t end = items.size();
            if (action == "restore")
                while (end && items[end - 1].at("kind") == "hook")
                    --end;
            const size_t index = action == "take" || !end ? 0 : end - 1;
            if (!end || items[index].at("kind") == "hook") {
                fail(409, "no_pending_message");
                return false;
            }
            result["message"] = items[index].at("text");
            state.entries.erase(index);
            items.erase(index);
            return true;
        });
        if (!snapshot)
            return fail(404, "chat_not_found");
        if (res.status == 409)
            return;
        result["items"] = std::move(items);
        result["revision"] = snapshot->revision;
        res.set_content(result.dump(), "application/json");
    } catch (const std::exception&) {
        fail(500, "pending_storage_error");
    }
}
} // namespace

// ── setup_http_api ────────────────────────────────────────────────────────────

void setup_http_api(httplib::Server& svr, const HttpSecurityConfig& security) {
    install_http_security(svr, security);
    // Start with 4 idle worker threads and scale dynamically up to the pool
    // maximum under concurrency, shrinking back after 3s idle. A stream holds
    // its thread, for up to 2s after its client left, and so does an idle
    // connection for 5s: several apps switching chats need far more threads
    // than cores, all of them waiting.
    constexpr size_t chat_streams = 80, status_streams = 24, requests = 24;
    auto stream_slots = std::make_shared<nebula::http::StreamSlots>(chat_streams);
    nebula::http::install_admission(svr, 4, chat_streams + status_streams + requests, 256, 32,
                                    http_message_policy(security, stream_slots));
    // Each app's status stream says whether the runtime is reachable, so the
    // streams of its chats must not be able to take its place.
    auto status_slots = std::make_shared<nebula::http::StreamSlots>(status_streams);
    svr.set_payload_max_length(10 * 1024 * 1024);
    nebula::http::setup_workspace_routes(svr);
    nebula::http::setup_auth_routes(svr);
    nebula::http::setup_provider_routes(svr);
    nebula::http::setup_chat_turn_routes(svr, stream_slots);

    nebula::http::setup_terminal_routes(svr, stream_slots);
    nebula::http::setup_frontend_routes(svr, stream_slots);

    // ── Health check ──────────────────────────────────────────────────────────
    svr.Get("/", [](const httplib::Request&, httplib::Response& res) {
        set_cors(res);
        res.set_content(R"({"status":"ok"})", "application/json");
    });
    svr.Get("/health", [](const httplib::Request&, httplib::Response& res) {
        set_cors(res);
        res.set_content(R"({"status":"ok"})", "application/json");
    });
    svr.Get("/health/live", [](const httplib::Request&, httplib::Response& res) {
        set_cors(res);
        res.set_content(nebula::runtime::liveness_json().dump(), "application/json");
    });
    svr.Get("/health/ready", [](const httplib::Request&, httplib::Response& res) {
        set_cors(res);
        if (!nebula::runtime::ready())
            res.status = 503;
        res.set_content(nebula::runtime::readiness_json().dump(), "application/json");
    });
    svr.Get("/version", [](const httplib::Request&, httplib::Response& res) {
        set_cors(res);
        res.set_content(nebula::runtime::version_json().dump(), "application/json");
    });
    svr.Get("/runtime/capabilities", [](const httplib::Request&, httplib::Response& res) {
        set_cors(res);
        json capabilities = nebula::runtime::capabilities_json();
        // The folder new chats start in, for hosts that pass no metadata.
        capabilities["workspace_root"] = nebula_workspace_root();
        res.set_content(capabilities.dump(), "application/json");
    });
    svr.Get("/diagnostics/resources", [](const httplib::Request&, httplib::Response& res) {
        set_cors(res);
        const auto tasks = TaskSupervisor::instance().active_count();
        json resources = SessionManager::instance().resource_snapshot();
        resources["active_tasks"] = tasks;
        resources["allocator"] = nebula::allocator_snapshot();
        resources["chat_mutexes"] = chat_mutex_registry_size();
        resources["hook_order_entries"] = hook_order_registry_size();
        resources["completed_replay_byte_limit"] = EventChannel::completed_byte_limit;
        resources["completed_replay_event_limit"] = EventChannel::completed_event_limit;
        res.set_content(resources.dump(), "application/json");
    });

    // ── List sessions ─────────────────────────────────────────────────────────
    svr.Get("/sessions", [](const httplib::Request&, httplib::Response& res) {
        set_cors(res);
        json out = chat_registry_json();
        nebula::http::wsl::add_chats(out, "chats");
        out = nebula::http::wsl::with_runs(std::move(out));
        out["sessions"] = out.value("chats", json::array());
        out.erase("chats");
        res.set_content(out.dump(), "application/json");
    });

    // ── Active runs ──────────────────────────────────────────────────────────
    //
    // GET /runs
    // Returns every in-flight agent run, suitable for TUI/web activity views.
    svr.Get("/runs/events", [status_slots](const httplib::Request&, httplib::Response& res) {
        auto slot = status_slots->acquire(res);
        if (!slot)
            return;
        set_cors(res);
        auto* bus = &RunStatusBus::instance();
        std::uint64_t cursor = bus->cursor();
        const json initial = nebula::http::wsl::with_runs(RunRegistry::instance().snapshot_json());

        res.set_header("Cache-Control", "no-cache");
        res.set_header("X-Accel-Buffering", "no");
        res.set_chunked_content_provider(
            "text/event-stream", [bus, cursor, initial, slot, sent_snapshot = false](size_t, httplib::DataSink& sink) mutable -> bool {
                if (!sent_snapshot) {
                    sent_snapshot = true;
                    json snapshot = {{"type", "run_snapshot"}, {"runs", initial.value("runs", json::array())}};
                    std::string wire = sse(snapshot);
                    return sink.write(wire.data(), wire.size());
                }

                auto event = bus->pop(cursor, std::chrono::seconds(2));
                if (!event) {
                    static constexpr char heartbeat[] = ": heartbeat\n\n";
                    return sink.write(heartbeat, sizeof(heartbeat) - 1);
                }
                std::string wire = sse(*event);
                return sink.write(wire.data(), wire.size());
            });
    });

    svr.Get("/runs", [](const httplib::Request&, httplib::Response& res) {
        set_cors(res);
        res.set_content(nebula::http::wsl::with_runs(RunRegistry::instance().snapshot_json()).dump(), "application/json");
    });

    // POST /runs/:id/cancel
    // Requests cancellation for runs that expose a cancellable token.
    svr.Post(R"(/runs/([^/]+)/cancel)", [](const httplib::Request& req, httplib::Response& res) {
        set_cors(res);
        std::string run_id = req.matches[1];
        bool ok = RunRegistry::instance().cancel(run_id);
        if (!ok) {
            res.status = 404;
            res.set_content(R"({"ok":false,"error":"run not found or not cancellable"})", "application/json");
            return;
        }
        res.set_content(R"({"ok":true})", "application/json");
    });

    // POST /chat/:name/cancel
    // Gracefully stops the chat's current turn after its provider response
    // drains, whatever started it (a send, a queued message, a hook, a notice).
    // The queue stays: the next queued item runs after it.
    svr.Post(R"(/chat/([^/]+)/cancel)", [](const httplib::Request& req, httplib::Response& res) {
        set_cors(res);
        std::string chat_name = req.matches[1];
        if (!cancel_chat_turn(chat_name)) {
            res.status = 404;
            res.set_content(R"({"ok":false,"error":"no active turn"})", "application/json");
            return;
        }
        res.status = 202;
        res.set_content(R"({"ok":true,"status":"cancelling"})", "application/json");
    });

    // A composer's pending input is durable but never schedules a turn.
    svr.Get(R"(/chat/([^/]+)/pending)", pending_input_route);
    svr.Post(R"(/chat/([^/]+)/pending)", pending_input_route);

    // The chat's queue: the user's messages sent while it was busy and hooks
    // waiting for it, in the order they will run. Changes also stream on
    // /chat/:name/events as {"type":"queue","items":[...]}.
    svr.Get(R"(/chat/([^/]+)/queue)", [](const httplib::Request& req, httplib::Response& res) {
        set_cors(res);
        res.set_content(json{{"items", queued_work(req.matches[1])}}.dump(), "application/json");
    });
    // POST /chat/:name/queue {"message": "..."}: runs after what is already
    // queued, as the user's own turn.
    svr.Post(R"(/chat/([^/]+)/queue)", [](const httplib::Request& req, httplib::Response& res) {
        set_cors(res);
        const auto body = json::parse(req.body, nullptr, false);
        const std::string message = body.is_object() ? body.value("message", "") : "";
        if (message.empty()) {
            res.status = 400;
            res.set_content(R"({"ok":false,"error":"message is required"})", "application/json");
            return;
        }
        const std::string id = enqueue_user_message(req.matches[1], message);
        res.status = 202;
        res.set_content(json{{"ok", true}, {"id", id}}.dump(), "application/json");
    });
    // DELETE /chat/:name/queue/:id: takes back one of the user's messages.
    svr.Delete(R"(/chat/([^/]+)/queue/([^/]+))", [](const httplib::Request& req, httplib::Response& res) {
        set_cors(res);
        if (!remove_queued_message(req.matches[1], req.matches[2])) {
            res.status = 404;
            res.set_content(R"({"ok":false,"error":"no queued message with that id"})", "application/json");
            return;
        }
        res.set_content(R"({"ok":true})", "application/json");
    });
    // POST /chat/:name/queue/:id/steer: the running turn takes this message
    // before its next model request, without stopping anything. If the turn
    // ends first, the message runs next, ahead of waiting hooks.
    svr.Post(R"(/chat/([^/]+)/queue/([^/]+)/steer)", [](const httplib::Request& req, httplib::Response& res) {
        set_cors(res);
        const std::string chat = req.matches[1];
        if (!steer_queued_message(chat, req.matches[2])) {
            res.status = 404;
            res.set_content(R"({"ok":false,"error":"no queued message with that id"})", "application/json");
            return;
        }
        res.status = 202;
        res.set_content(R"({"ok":true})", "application/json");
    });

    // The user's own subagent: a child chat with the parent's recent context.
    svr.Post(R"(/chat/([^/]+)/subagents)", [](const httplib::Request& req, httplib::Response& res) {
        set_cors(res);
        auto fail = [&](int code, const std::string& error) {
            res.status = code;
            res.set_content(json{{"error", error}}.dump(), "application/json");
        };
        const std::string parent = req.matches[1];
        const auto body = json::parse(req.body, nullptr, false);
        if (!body.is_object() || !body.contains("task") || !body["task"].is_string() || body["task"].get<std::string>().empty() ||
            (body.contains("agent") && !body["agent"].is_string()) || (body.contains("start") && !body["start"].is_boolean()))
            return fail(400, "task must be a nonempty string");
        if (!chat_exists(parent))
            return fail(404, "chat not found");
        try {
            const auto created = create_user_subagent(parent, body["task"], body.value("agent", ""));
            if (!created.error.empty())
                return fail(400, created.error);
            if (body.value("start", true))
                RunService::start_subagent(created.chat);
            res.status = 201;
            res.set_content(json{{"chat", created.chat}, {"parent", parent}, {"agent", created.agent}}.dump(), "application/json");
        } catch (const std::exception& error) {
            fail(500, error.what());
        }
    });

    // Writes a subagent's report into its parent chat. Waits for the model;
    // cancel it like any other run of this chat.
    svr.Post(R"(/chat/([^/]+)/report)", [](const httplib::Request& req, httplib::Response& res) {
        set_cors(res);
        auto fail = [&](int code, const std::string& error) {
            res.status = code;
            res.set_content(json{{"error", error}}.dump(), "application/json");
        };
        const std::string child = req.matches[1];
        const auto body = req.body.empty() ? json::object() : json::parse(req.body, nullptr, false);
        if (!body.is_object() || (body.contains("note") && !body["note"].is_string()))
            return fail(400, "note must be a string");
        if (!chat_exists(child))
            return fail(404, "chat not found");
        const auto parent = load_session_meta(child).parent_chat;
        for (const auto& run : RunRegistry::instance().snapshot())
            if (run.chat_name == child)
                return fail(409, "the subagent is still running");
        ChatLock guard(child, [] {
            return g_stop.load();
        });
        if (!guard.owns_lock())
            return fail(503, "the runtime is stopping");
        try {
            SessionManager::instance().get_or_create(child);
            const auto report = RunService::report_to_parent(child, body.value("note", ""), load_chat(child));
            if (report.outcome.error_code == "not_a_subagent")
                return fail(400, report.outcome.error);
            if (!report.outcome.completed() || report.text.empty())
                return fail(502, "Could not create subagent report.");
            res.set_content(json{{"chat", child}, {"parent", parent}, {"report", report.text}}.dump(), "application/json");
        } catch (const std::exception& error) {
            fail(500, error.what());
        }
    });

    // Workspace change history is backed by Nubols' private shadow Git
    // ledger. These routes never operate on the user's repository metadata.
    svr.Get("/changes", [](const httplib::Request& req, httplib::Response& res) {
        set_cors(res);
        const std::string chat = req.has_param("chat") ? req.get_param_value("chat") : "";
        json result = list_workspace_changes("", chat);
        if (result.contains("error"))
            res.status = 500;
        res.set_content(result.dump(), "application/json");
    });

    // GET /changes/combined?from=<id>&to=<id>: one file's net diff over a run
    // of its changes (the first change's before state to the last's after).
    svr.Get("/changes/combined", [](const httplib::Request& req, httplib::Response& res) {
        set_cors(res);
        json result = combined_workspace_patch("", req.get_param_value("from"), req.get_param_value("to"));
        if (result.contains("error"))
            res.status = 404;
        res.set_content(result.dump(), "application/json");
    });

    svr.Get(R"(/changes/([^/]+))", [](const httplib::Request& req, httplib::Response& res) {
        set_cors(res);
        json result = show_workspace_change("", req.matches[1]);
        if (result.contains("error"))
            res.status = 404;
        res.set_content(result.dump(), "application/json");
    });

    svr.Post(R"(/changes/([^/]+)/(revert|unrevert))", [](const httplib::Request& req, httplib::Response& res) {
        set_cors(res);
        const std::string workspace;
        const std::string change_id = req.matches[1];
        const std::string action = req.matches[2];
        json shown = show_workspace_change(workspace, change_id);
        const std::string chat = shown.value("change", json::object()).value("session", "");

        // A frontend revert is a passive state mutation. Serialize it with
        // the session so it cannot race an active turn, but never enqueue or
        // invoke a turn here.
        ChatLock chat_lock;
        if (!chat.empty()) {
            chat_lock = ChatLock(chat, [] {
                return g_stop.load();
            });
            if (!chat_lock.owns_lock()) {
                res.status = 503;
                return;
            }
        }

        json result = mutate_workspace_change(workspace, change_id, action);
        if (result.contains("error"))
            res.status = 409;
        if (!result.contains("error") && !chat.empty()) {
            const json change = result.value("change", json::object());
            update_chat(chat, [&](json& messages) {
                sync_workspace_change_event(messages, change_id, action, change);
            });
        }
        res.set_content(result.dump(), "application/json");
    });

    // Browser adapters provide their callback URI, then submit the returned state/code.
    // Both routes retain the Runtime API's bearer authentication.
    // PUT /chat/:name/hooks
    // Body: {"paused": true|false}
    svr.Put(R"(/chat/([^/]+)/hooks)", [](const httplib::Request& req, httplib::Response& res) {
        set_cors(res);
        std::string chat_name = req.matches[1];
        json body;
        try {
            body = json::parse(req.body);
        } catch (...) {
            res.status = 400;
            res.set_content("bad json", "text/plain");
            return;
        }
        if (!body.contains("paused") || !body["paused"].is_boolean()) {
            res.status = 400;
            res.set_content("missing boolean 'paused'", "text/plain");
            return;
        }
        bool paused = body["paused"].get<bool>();
        save_session_hooks_paused(chat_name, paused);
        res.set_content(json{{"ok", true}, {"paused", paused}}.dump(), "application/json");
    });

    // A client owns its selection. Creating a draft does not switch the
    // runtime's active chat or write a transcript.
    svr.Post("/chats/transient", [](const httplib::Request&, httplib::Response& res) {
        set_cors(res);
        const auto key = new_transient_chat_id();
        SessionManager::instance().get_or_create(key);
        res.status = 201;
        res.set_content(json{{"chat", key}, {"transient", true}, {"history_revision", "transient"}}.dump(), "application/json");
    });

    svr.Delete(R"(/chat/([^/]+)/transient)", [](const httplib::Request& req, httplib::Response& res) {
        set_cors(res);
        const std::string key = req.matches[1];
        if (!is_transient_chat(key)) {
            res.status = 400;
            return;
        }
        ChatLock guard(key);
        auto& sessions = SessionManager::instance();
        if (!sessions.get(key)) {
            res.status = 404;
            return;
        }
        res.status = sessions.release_unused_transient(key) ? 204 : 409;
    });

    // PUT /chat/:name/title  Body: {"title": "..."}
    // The user's title for the chat. Its key (and URL) stays the same.
    svr.Put(R"(/chat/([^/]+)/title)", [](const httplib::Request& req, httplib::Response& res) {
        set_cors(res);
        std::string chat_name = req.matches[1];
        const json body = json::parse(req.body, nullptr, false);
        if (!body.is_object() || !body.contains("title") || !body["title"].is_string()) {
            res.status = 400;
            res.set_content("missing string 'title'", "text/plain");
            return;
        }
        const std::string title = user_chat_title(body["title"].get<std::string>());
        if (title.empty()) {
            res.status = 400;
            res.set_content("the title is empty", "text/plain");
            return;
        }
        if (body.contains("publish_transient") && !body["publish_transient"].is_boolean()) {
            res.status = 400;
            return;
        }
        const bool publish = body.value("publish_transient", false);
        if (publish) {
            if (!is_transient_chat(chat_name)) {
                res.status = 400;
                return;
            }
            ChatLock guard(chat_name, [&] {
                return g_stop.load() || req.is_connection_closed();
            });
            if (!guard.owns_lock()) {
                res.status = 503;
                return;
            }
            if (!SessionManager::instance().get(chat_name)) {
                res.status = 404;
                return;
            }
            // Two chats may share a title, but not a key.
            const std::string base = sanitize_chat_title(title);
            std::string key = base;
            for (int i = 2; key.empty() || chat_namespace_exists(key); ++i)
                key = (base.empty() ? std::string("chat") : base) + "_" + std::to_string(i);
            try {
                nebula::runtime::publish_transient_session(chat_name, key, load_chat(chat_name));
            } catch (const ChatHistoryConflict&) {
                res.status = 409;
                return;
            }
            chat_name = key;
        }
        const auto meta = update_session_meta(chat_name, [&](SessionMeta& current) {
            current.display_name = title;
        });
        if (!meta) {
            res.status = 404;
            res.set_content("chat not found", "text/plain");
            return;
        }
        SessionManager::instance().set_meta(chat_name, *meta);
        RunStatusBus::instance().publish({{"type", "chat_title"}, {"chat", chat_name}, {"display_name", title}});
        json result = {{"ok", true}, {"display_name", title}};
        if (publish)
            result["chat"] = chat_name;
        res.set_content(result.dump(), "application/json");
    });

    // PUT /chat/:name/pin  Body: {"pinned": true|false}
    svr.Put(R"(/chat/([^/]+)/pin)", [](const httplib::Request& req, httplib::Response& res) {
        set_cors(res);
        const std::string chat_name = req.matches[1];
        const json body = json::parse(req.body, nullptr, false);
        if (!body.is_object() || !body.contains("pinned") || !body["pinned"].is_boolean()) {
            res.status = 400;
            res.set_content("missing boolean 'pinned'", "text/plain");
            return;
        }
        if (!is_transient_chat(chat_name) && !chat_exists(chat_name)) {
            res.status = 404;
            res.set_content("chat not found", "text/plain");
            return;
        }
        save_session_pinned(chat_name, body["pinned"].get<bool>());
        res.set_content(json{{"ok", true}, {"pinned_at_ms", load_session_pinned_at(chat_name)}}.dump(), "application/json");
    });

    // PUT /chat/:name/read  The user has seen the chat's last reply.
    svr.Put(R"(/chat/([^/]+)/read)", [](const httplib::Request& req, httplib::Response& res) {
        set_cors(res);
        const std::string chat_name = req.matches[1];
        if (!is_transient_chat(chat_name) && !chat_exists(chat_name)) {
            res.status = 404;
            res.set_content("chat not found", "text/plain");
            return;
        }
        nebula::runtime::mark_chat_read(chat_name);
        res.set_content(json{{"ok", true}}.dump(), "application/json");
    });

    nebula::http::setup_configuration_routes(svr);

    svr.Delete(R"(/chat/([^/]+)/agent)", [](const httplib::Request& req, httplib::Response& res) {
        set_cors(res);
        std::string chat_name = req.matches[1];
        // Remove and re-create so the session has no agent.
        SessionManager::instance().remove(chat_name);
        SessionManager::instance().get_or_create(chat_name);
        save_session_agent(chat_name, "", "");
        res.set_content(R"({"ok":true})", "application/json");
    });

    // ── Get full session state ────────────────────────────────────────────────
    //
    // GET /chat/:name/session
    // Returns the effective runtime config for the session: what model is
    // actually used, which tools are active and their permissions, etc.
    // Works even for sessions that have never sent a message (returns defaults).
    // ?view=settings leaves out the log of every model request, which grows
    // with the chat.
    svr.Get(R"(/chat/([^/]+)/session)", [](const httplib::Request& req, httplib::Response& res) {
        set_cors(res);
        std::string chat_name = req.matches[1];
        const bool with_request_log = req.get_param_value("view") != "settings";
        const auto state = session_state_json(chat_name, with_request_log);
        res.set_content(state.dump(), "application/json");
    });

    // Change the directory used by relative Bash and file-tool paths without
    // triggering an agent turn. Accept workspace-relative or explicit external
    // project directories, matching the standalone session model.
    svr.Put(R"(/chat/([^/]+)/cwd)", [](const httplib::Request& req, httplib::Response& res) {
        set_cors(res);
        json body;
        try {
            body = json::parse(req.body);
        } catch (...) {
            res.status = 400;
            res.set_content("bad json", "text/plain");
            return;
        }
        if (!body.contains("path") || !body["path"].is_string()) {
            res.status = 400;
            res.set_content("path must be a string", "text/plain");
            return;
        }

        const std::string chat_name = req.matches[1];
        ChatLock chat_lock(chat_name, [] {
            return g_stop.load();
        });
        if (!chat_lock.owns_lock()) {
            res.status = 503;
            return;
        }
        const auto change = nebula::runtime::configure_session_cwd(chat_name, body["path"].get<std::string>());
        if (!change.error.empty()) {
            res.status = 400;
            res.set_content(json{{"ok", false}, {"error", change.error}}.dump(), "application/json");
            return;
        }
        if (!is_transient_chat(chat_name) && change.previous != change.resolved) {
            update_chat(chat_name, [&](json& messages) {
                if (!messages.empty())
                    append_session_cwd_event(messages, change.previous, change.resolved);
            });
        }
        json state = session_state_json(chat_name);
        state["ok"] = true;
        res.set_content(state.dump(), "application/json");
    });

    // Security mode changes affect subsequent tool calls and never trigger an
    // agent turn. The executor snapshots the mode at the start of each turn.
    svr.Put(R"(/chat/([^/]+)/security-mode)", [](const httplib::Request& req, httplib::Response& res) {
        set_cors(res);
        json body;
        try {
            body = json::parse(req.body);
        } catch (...) {
            res.status = 400;
            res.set_content("bad json", "text/plain");
            return;
        }
        const std::string chat_name = req.matches[1];
        const auto configured = nebula::runtime::configure_session(chat_name, {{"security_mode", body.value("mode", json())}});
        if (configured.contains("error")) {
            res.status = 400;
            res.set_content(configured.dump(), "application/json");
            return;
        }
        json state = session_state_json(chat_name);
        state["ok"] = true;
        res.set_content(state.dump(), "application/json");
    });

    // Match the TUI /effort command. "default" clears the session override,
    // revealing the selected agent's effort (or the global config fallback).
    svr.Put(R"(/chat/([^/]+)/effort)", [](const httplib::Request& req, httplib::Response& res) {
        set_cors(res);
        json body;
        try {
            body = json::parse(req.body);
        } catch (...) {
            res.status = 400;
            res.set_content("bad json", "text/plain");
            return;
        }

        const std::string chat_name = req.matches[1];
        const auto configured = nebula::runtime::configure_session(chat_name, {{"reasoning_effort", body.value("effort", json())}});
        if (configured.contains("error")) {
            res.status = 400;
            res.set_content(configured.dump(), "application/json");
            return;
        }
        res.set_content(session_state_json(chat_name).dump(), "application/json");
    });

    // Organization-neutral local statistics; the enclosing Runtime API auth
    // protects both inspection and explicit statistics clearing.
    svr.Get("/usage", [](const httplib::Request& req, httplib::Response& res) {
        set_cors(res);
        int days = 30;
        if (req.has_param("days")) {
            const auto text = req.get_param_value("days");
            const auto parsed = std::from_chars(text.data(), text.data() + text.size(), days);
            if (parsed.ec != std::errc{} || parsed.ptr != text.data() + text.size() || days < 1 || days > 3650) {
                res.status = 400;
                res.set_content(R"({"error":"Usage period must be 1 to 3650 days"})", "application/json");
                return;
            }
        }
        try {
            auto snapshot = nebula::runtime::usage_dashboard_snapshot(days);
            snapshot["claudeUsageWindows"] = claude_cli_usage_windows();
            snapshot["planWindows"] = nebula::runtime::plan_windows();
            res.set_content(snapshot.dump(), "application/json");
        } catch (...) {
            res.status = 500;
            res.set_content(R"({"error":"Cannot read local usage statistics"})", "application/json");
        }
    });
    // Subscription plan windows as providers last reported them. With refresh=1
    // the providers are asked first, which takes a few seconds.
    svr.Get("/usage/limits", [](const httplib::Request& req, httplib::Response& res) {
        set_cors(res);
        if (req.get_param_value("refresh") == "1")
            refresh_plan_limits(std::chrono::seconds(12));
        res.set_content(nebula::Json{{"windows", nebula::runtime::plan_windows()}, {"askable", plan_limit_providers()}}.dump(),
                        "application/json");
    });
    svr.Delete("/usage", [](const httplib::Request&, httplib::Response& res) {
        set_cors(res);
        try {
            nebula::runtime::clear_usage_statistics();
            res.set_content(R"({"ok":true})", "application/json");
        } catch (...) {
            res.status = 500;
            res.set_content(R"({"error":"Cannot clear local usage statistics"})", "application/json");
        }
    });

    // Catalog used by both the TUI /models picker and the web session picker.
    svr.Get("/models", [](const httplib::Request&, httplib::Response& res) {
        set_cors(res);
        // Discovery sources are independent network/process calls; overlap them.
        std::vector<std::string> catalog_warnings;
        auto catalog_future = std::async(std::launch::async, [&] {
            return discover_catalog_models(&catalog_warnings);
        });
        std::string chatgpt_warning;
        const bool chatgpt_configured = chatgpt_has_credentials();
        auto chatgpt_future = std::async(std::launch::async, [&] {
            return chatgpt_configured ? chatgpt_list_models(&chatgpt_warning) : std::vector<CodexModelInfo>{};
        });
        auto claude_future = std::async(std::launch::async, [] {
            auto status = claude_cli_status();
            auto found = claude_cli_models(status);
            return std::make_pair(std::move(status), std::move(found));
        });
        auto antigravity_future = std::async(std::launch::async, [] {
            auto status = antigravity_status();
            auto found = antigravity_models(status);
            return std::make_pair(std::move(status), std::move(found));
        });
        auto catalog_models = catalog_future.get();
        std::set<std::string> discovered;
        for (const auto& model : catalog_models)
            discovered.insert(model.provider);
        auto account_models = chatgpt_future.get();
        auto [claude, claude_models] = claude_future.get();
        auto [antigravity, antigravity_models_list] = antigravity_future.get();
        json models = json::array();
        for (const auto& model : built_in_runtime_models()) {
            if (config_get_api_key(model.provider).empty())
                continue;
            models.push_back({{"slug", model.slug},
                              {"display_name", model.display_name},
                              {"description", model.description},
                              {"provider", model.provider},
                              {"reasoning_efforts", model.reasoning_efforts}});
        }
        for (const auto& model : catalog_models) {
            models.push_back({{"slug", model.slug},
                              {"display_name", model.display_name},
                              {"description", model.description},
                              {"provider", model.provider},
                              {"reasoning_efforts", model.reasoning_efforts}});
        }
        for (const auto& model : account_models) {
            models.push_back({{"slug", "openai-chatgpt/" + model.slug},
                              {"display_name", model.display_name},
                              {"description", model.description},
                              {"provider", "openai-chatgpt"}});
        }
        for (const auto& model : claude_models) {
            models.push_back({{"slug", model.slug}, {"display_name", model.display_name}, {"provider", model.provider}});
        }
        for (const auto& model : antigravity_models_list) {
            models.push_back({{"slug", model.slug},
                              {"display_name", model.display_name},
                              {"description", model.description},
                              {"provider", model.provider},
                              {"reasoning_efforts", model.reasoning_efforts}});
        }
        json providers = json::array();
        for (const auto& provider : built_in_providers()) {
            providers.push_back({{"id", provider.id},
                                 {"display_name", provider.display_name},
                                 // Ollama needs no key: it counts as configured while it serves models.
                                 {"configured", provider.id == "openai-chatgpt" ? chatgpt_configured
                                                : provider.id == "ollama"       ? discovered.count("ollama") > 0
                                                                                : !config_get_api_key(provider.id).empty()}});
        }
        for (const auto& provider : added_providers())
            providers.push_back({{"id", provider.id}, {"display_name", provider.name}, {"type", provider.type}, {"configured", true}});
        if (claude.value("status", "") != "unavailable")
            providers.push_back({{"id", "claude-agent"}, {"display_name", "Claude Code"}, {"configured", claude["authenticated"]}});
        if (antigravity.value("status", "") != "unavailable")
            providers.push_back(
                {{"id", "antigravity"}, {"display_name", "Antigravity"}, {"configured", antigravity["authenticated"]}});
        json warnings = json::array();
        for (const auto& warning : catalog_warnings)
            warnings.push_back(warning);
        if (!chatgpt_warning.empty())
            warnings.push_back(chatgpt_warning);
        std::string combined_warning;
        for (const auto& item : warnings) {
            if (!combined_warning.empty())
                combined_warning += " ";
            combined_warning += item.get<std::string>();
        }
        res.set_content(json{{"models", std::move(models)},
                             {"providers", std::move(providers)},
                             {"default_model", config_get_model()},
                             {"warning", combined_warning.empty() ? json(nullptr) : json(combined_warning)},
                             {"warnings", std::move(warnings)}}
                            .dump(),
                        "application/json");
    });

    // Match /models selection. "default" clears the model/provider override;
    // an explicit catalog model selects the Codex runtime for this session.
    svr.Put(R"(/chat/([^/]+)/model)", [](const httplib::Request& req, httplib::Response& res) {
        set_cors(res);
        json body;
        try {
            body = json::parse(req.body);
        } catch (...) {
            res.status = 400;
            res.set_content("bad json", "text/plain");
            return;
        }
        if (!body.contains("model") || !body["model"].is_string()) {
            res.status = 400;
            res.set_content("model must be a model slug or default", "text/plain");
            return;
        }

        const std::string model = body["model"].get<std::string>();
        if (model.empty()) {
            res.status = 400;
            res.set_content("model must be a model slug or default", "text/plain");
            return;
        }
        const std::string chat_name = req.matches[1];
        const RuntimeModelInfo selected = model == "default" ? RuntimeModelInfo{} : resolve_runtime_model(model);
        nebula::runtime::configure_model_selection(chat_name, selected.provider, selected.url, selected.slug);
        res.set_content(session_state_json(chat_name).dump(), "application/json");
    });

    // Exact prompt/tool transparency endpoint. This is intentionally separate
    // from the compact session summary because the prompt can be large.
    svr.Get(R"(/chat/([^/]+)/system-prompt)", [](const httplib::Request& req, httplib::Response& res) {
        set_cors(res);
        const std::string chat_name = req.matches[1];
        Session session = SessionManager::instance().get_or_create(chat_name);
        std::string prompt;
        json parts = json::array();
        for (const auto& part : session.system_prompt_parts()) {
            prompt += part.separator + part.text;
            parts.push_back({{"kind", part.kind}, {"name", part.name}, {"path", part.path}, {"text", part.text}});
        }
        res.set_content(json{{"chat", chat_name},
                             {"system_prompt", std::move(prompt)},
                             {"parts", std::move(parts)},
                             {"tools", session.effective_tools_json()}}
                            .dump(),
                        "application/json");
    });

    // ── List chats ────────────────────────────────────────────────────────────
    //
    // GET /chats
    // Returns [{name, agent?, description?}] — agent and description come from
    // the persisted session-agent record written by save_session_agent().
    svr.Get("/chats/search", [](const httplib::Request& req, httplib::Response& res) {
        set_cors(res);
        try {
            auto integer = [&](const char* key, int fallback) {
                if (!req.has_param(key))
                    return fallback;
                const auto value = req.get_param_value(key);
                if (value.empty() || value.find_first_not_of("0123456789") != std::string::npos)
                    throw std::invalid_argument("invalid pagination");
                return std::stoi(value);
            };
            const auto query = req.get_param_value("q");
            const int limit = integer("limit", 20), offset = integer("offset", 0);
            if (query.size() > 512 || limit < 1 || limit > 100)
                throw std::invalid_argument("invalid search parameters");
            json page = search_chats(query, limit, offset);
            nebula::http::wsl::add_search(page, query, limit, offset);
            res.set_content(page.dump(), "application/json");
        } catch (const std::invalid_argument&) {
            res.status = 400;
            res.set_content(json{{"error", "Invalid search parameters"}}.dump(), "application/json");
        } catch (const std::out_of_range&) {
            res.status = 400;
            res.set_content(json{{"error", "Invalid pagination"}}.dump(), "application/json");
        }
    });

    svr.Get("/chats", [](const httplib::Request& req, httplib::Response& res) {
        set_cors(res);
        if (req.get_param_value("view") != "selection") {
            json list = chat_registry_json();
            nebula::http::wsl::add_chats(list, "chats");
            res.set_content(nebula::http::wsl::with_runs(std::move(list)).dump(), "application/json");
            return;
        }
        const auto scope = req.get_param_value("scope");
        const auto order = req.get_param_value("order");
        const auto saved = req.get_param_value("saved");
        const auto details = req.get_param_value("details");
        if ((!scope.empty() && scope != "all" && scope != "project") || (!order.empty() && order != "recent") ||
            (!saved.empty() && saved != "true" && saved != "false") || (!details.empty() && details != "true" && details != "false")) {
            res.status = 400;
            res.set_content("invalid chat selection", "text/plain");
            return;
        }
        // A frontend in another folder of a shared runtime names its own.
        const auto from = req.get_param_value("cwd");
        std::error_code from_error;
        const bool own_folder =
            !from.empty() && std::filesystem::path(from).is_absolute() && std::filesystem::is_directory(from, from_error);
        const auto project = discover_project_root(own_folder ? from : nebula_workspace_root());
        const ChatSelection options{req.get_param_value("current"), scope == "project" ? project : std::string{}, saved == "true",
                                    order == "recent"};
        auto selection = chat_selection_json(options, details != "false");
        selection["runtime_project"] = project;
        res.set_content(selection.dump(), "application/json");
    });

    // A user explicitly opening a legacy chat adopts this runtime's workspace.
    // Listing a chat must never make that choice.
    svr.Post(R"(/chat/([^/]+)/resume)", [](const httplib::Request& req, httplib::Response& res) {
        set_cors(res);
        const std::string name = req.matches[1];
        if (!chat_exists(name)) {
            res.status = 404;
            res.set_content("chat not found", "text/plain");
            return;
        }
        const auto location = session_location(name);
        if (location.known && !location.available) {
            res.status = 409;
            res.set_content(json{{"error", "directory_missing"}, {"cwd", location.cwd}}.dump(), "application/json");
            return;
        }
        const auto body = json::parse(req.body.empty() ? "{}" : req.body, nullptr, false);
        ensure_session_location(name, body.is_object() ? body.value("cwd", std::string{}) : std::string{});
        res.set_content(json{{"chat", name}, {"cwd", load_session_cwd(name)}, {"legacy", !location.known}}.dump(), "application/json");
    });

    // The user's sidebar order: session names and project keys, first to last.
    // Names it doesn't list keep the client's default place. Stored per
    // runtime, so every device shows the same order.
    svr.Get("/sidebar/order", [](const httplib::Request&, httplib::Response& res) {
        set_cors(res);
        json stored = nebula::json_io::load_object(nebula_dir() + "/sidebar-order.json");
        json out = {{"chats", json::array()}, {"projects", json::array()}};
        for (const char* key : {"chats", "projects"})
            if (stored.contains(key) && stored[key].is_array())
                out[key] = stored[key];
        res.set_content(out.dump(), "application/json");
    });

    // PUT /sidebar/order  Body: {"chats": [name...], "projects": [key...]}
    svr.Put("/sidebar/order", [](const httplib::Request& req, httplib::Response& res) {
        set_cors(res);
        const json body = json::parse(req.body, nullptr, false);
        const auto valid = [&](const char* key) {
            if (!body.is_object() || !body.contains(key) || !body[key].is_array() || body[key].size() > 10000)
                return false;
            for (const auto& item : body[key])
                if (!item.is_string() || item.get_ref<const std::string&>().empty() ||
                    item.get_ref<const std::string&>().size() > 4096)
                    return false;
            return true;
        };
        if (!valid("chats") || !valid("projects")) {
            res.status = 400;
            res.set_content("expected string arrays 'chats' and 'projects'", "text/plain");
            return;
        }
        const json order = {{"chats", body["chats"]}, {"projects", body["projects"]}};
        if (!nebula::json_io::atomic_write_json(nebula_dir() + "/sidebar-order.json", order)) {
            res.status = 500;
            res.set_content("cannot save sidebar order", "text/plain");
            return;
        }
        res.set_content(order.dump(), "application/json");
    });

    svr.Get("/commands", [](const httplib::Request&, httplib::Response& res) {
        set_cors(res);
        res.set_content(json{{"commands", nebula::runtime::command_catalog()}}.dump(), "application/json");
    });

    // ── Get chat history ──────────────────────────────────────────────────────
    svr.Get(R"(/chat/([^/]+))", [](const httplib::Request& req, httplib::Response& res) {
        set_cors(res);
        std::string name = req.matches[1];
        // ?limit=N[&before=<history index>][&after=<history index>] returns one
        // page, newest first loaded; without limit, the whole history (older clients).
        size_t limit = 0;
        long long before = -1, after = -1;
        try {
            if (req.has_param("limit")) {
                const std::string text = req.get_param_value("limit");
                if (text.empty() || text.find_first_not_of("0123456789") != std::string::npos)
                    throw std::invalid_argument("limit");
                limit = std::stoul(text);
                if (limit < 1 || limit > 1000)
                    throw std::out_of_range("limit");
            }
            for (const auto& [param, value] : {std::pair{"before", &before}, std::pair{"after", &after}}) {
                if (!req.has_param(param))
                    continue;
                const std::string text = req.get_param_value(param);
                if (!limit || text.empty() || text.find_first_not_of("0123456789") != std::string::npos)
                    throw std::invalid_argument(param);
                *value = std::stoll(text);
            }
        } catch (const std::exception&) {
            res.status = 400;
            res.set_content(json{{"error", "limit must be 1 to 1000; before and after need limit and a history index"}}.dump(),
                            "application/json");
            return;
        }
        const bool hide_thinking = load_config().value("hide_thinking", false);
        const std::string view = req.get_param_value("view");
        static nebula::http::ChatViewCache views;
        const std::string page_key = name + "\n" + std::to_string(hide_thinking) + "\npage\n" + std::to_string(limit);
        const std::string outline_key = name + "\n" + std::to_string(hide_thinking) + "\noutline";
        const bool latest_page = view.empty() && limit && before < 0 && after < 0;
        nebula::platform::FileStamp stamp;
        const bool stamped = (latest_page || view == "outline") && chat_history_stamp(name, stamp);
        if (stamped)
            if (auto body = views.get(latest_page ? page_key : outline_key, stamp)) {
                res.set_content(std::move(*body), "application/json");
                return;
            }
        // Declared first, so it hands the memory used below back to the system
        // after all of it is freed. The whole history needs the most.
        struct TrimOnExit {
            TrimOnExit() = default;
            TrimOnExit(const TrimOnExit&) = delete;
            TrimOnExit& operator=(const TrimOnExit&) = delete;
            ~TrimOnExit() {
                nebula::trim_process_memory();
            }
        } trim_on_exit;
        // One page, or the outline, without loading the whole history.
        if ((view.empty() && limit) || view == "outline") {
            static nebula::http::ChatIndexCache indexes;
            json outline, page;
            std::shared_ptr<const nebula::http::ChatFileIndex> index;
            read_chat_history(name, [&](const std::string& file) {
                index = view == "outline" ? nullptr : indexes.get(file);
                if (!index) {
                    auto built = nebula::http::index_chat_file(file, &outline);
                    if (!built)
                        return;
                    index = std::make_shared<const nebula::http::ChatFileIndex>(std::move(*built));
                    indexes.put(file, index);
                }
                if (view.empty())
                    if (auto found = nebula::http::read_chat_page(file, *index, limit, before, after))
                        page = std::move(*found);
            });
            std::string text;
            if (outline.is_array() && index) {
                text = json{{"chat", name}, {"history_revision", index->revision}, {"outline", std::move(outline)}}.dump();
                // The outline is asked for right after the page.
                views.put(outline_key, index->stamp, text);
            }
            if (page.is_object()) {
                for (auto& message : page["messages"])
                    message["history_revision"] = index->revision;
                page["chat"] = name;
                page["history_revision"] = index->revision;
                text = page.dump();
                if (latest_page)
                    views.put(page_key, index->stamp, text);
            }
            if (page.is_object() || (view == "outline" && !text.empty())) {
                res.set_content(std::move(text), "application/json");
                return;
            }
        }
        const auto snapshot = load_chat_snapshot(name);
        // Written while it was read: the stamp may be of the older history.
        nebula::platform::FileStamp loaded_stamp;
        const bool keep = stamped && chat_history_stamp(name, loaded_stamp) && loaded_stamp == stamp;
        if (view == "transcript") {
            if (limit) {
                res.status = 400;
                res.set_content("transcript view requires a complete history", "text/plain");
                return;
            }
            json body = {{"chat", name},
                         {"history_revision", snapshot.revision},
                         {"messages", transcript_for_api(snapshot.messages, hide_thinking)}};
            res.set_content(body.dump(), "application/json");
            return;
        }
        json messages = collapse_messages_for_api(snapshot.messages, hide_thinking);
        const auto outline = [&] {
            return json{{"chat", name}, {"history_revision", snapshot.revision}, {"outline", outline_of_api_messages(messages)}}
                .dump();
        };
        if (view == "outline") {
            std::string body = outline();
            if (keep)
                views.put(outline_key, stamp, body);
            res.set_content(std::move(body), "application/json");
            return;
        }
        // The outline is asked for next; it is cheap while the history is loaded.
        if (keep && latest_page)
            views.put(outline_key, stamp, outline());
        json body = {{"chat", name}, {"history_revision", snapshot.revision}};
        if (limit) {
            json page = page_of_api_messages(messages, limit, before, after);
            messages = std::move(page["messages"]);
            body["has_more"] = page["has_more"];
            body["first_index"] = page["first_index"];
        }
        for (auto& message : messages)
            message["history_revision"] = snapshot.revision;
        body["messages"] = std::move(messages);
        std::string text = body.dump();
        if (keep && latest_page)
            views.put(page_key, stamp, text);
        res.set_content(std::move(text), "application/json");
    });

    svr.Post(R"(/chat/([^/]+)/fork)", [](const httplib::Request& req, httplib::Response& res) {
        set_cors(res);
        try {
            const std::string source = req.matches[1];
            const auto body = json::parse(req.body);
            std::string target;
            if (body.contains("through_message") && body["through_message"] == "latest") {
                ChatLock guard(source, [&] {
                    return g_stop.load() || req.is_connection_closed();
                });
                if (!guard.owns_lock()) {
                    res.status = 503;
                    return;
                }
                target = fork_latest_chat(source);
            } else if (!body.contains("through_message") || !body["through_message"].is_number_unsigned())
                throw std::invalid_argument("through_message must be a durable history index or \"latest\"");
            else
                target = fork_chat(source, body["through_message"].get<size_t>(), body.value("history_revision", ""));
            res.status = 201;
            res.set_content(json{{"chat", target}, {"source", source}}.dump(), "application/json");
        } catch (const ChatHistoryConflict& error) {
            res.status = 409;
            res.set_content(json{{"error", error.what()}}.dump(), "application/json");
        } catch (const std::invalid_argument& error) {
            res.status = 400;
            res.set_content(json{{"error", error.what()}}.dump(), "application/json");
        } catch (const std::exception& error) {
            res.status = 500;
            res.set_content(json{{"error", error.what()}}.dump(), "application/json");
        }
    });

    svr.Post(R"(/chat/([^/]+)/images)", [](const httplib::Request& req, httplib::Response& res) {
        set_cors(res);
        try {
            const std::string content = json::parse(req.body).at("content").get<std::string>();
            bool found = false;
            for (const auto& message : load_chat(req.matches[1])) {
                if (message.value("role", "") == "user" && message.value("content", "") == content) {
                    found = true;
                    break;
                }
            }
            if (!found) {
                res.status = 404;
                return;
            }
            json images = json::array();
            for (const auto& image : nebula::runtime::input_images(content))
                images.push_back({{"label", image.label}, {"url", "data:" + image.media_type + ";base64," + image.base64}});
            res.set_content(json{{"images", images}}.dump(), "application/json");
        } catch (const std::exception&) {
            res.status = 400;
            res.set_content("Invalid message image request", "text/plain");
        }
    });

    // ── Delete chat ───────────────────────────────────────────────────────────
    svr.Delete(R"(/chat/([^/]+))", [](const httplib::Request& req, httplib::Response& res) {
        set_cors(res);
        std::string name = req.matches[1];
        if (req.get_param_value("strict") == "true" && !chat_exists(name)) {
            res.status = 404;
            res.set_content(R"({"error":"chat not found"})", "application/json");
            return;
        }
        cancel_registered_runs(name);
        // Acquire the per-chat mutex before deleting: this blocks until any
        // active agent turn for this chat has finished (and saved its output),
        // preventing save_chat() from recreating the file after deletion and
        // ensuring no dangling session reference remains in the worker thread.
        ChatLock guard(name, [] {
            return g_stop.load();
        });
        if (!guard.owns_lock()) {
            res.status = 503;
            return;
        }
        // DELETE is idempotent: a stale sidebar entry may already have been
        // removed by a previous request or by subagent cleanup.
        terminals::close_chat(name);
        drop_session_notices(name);
        if (delete_chat(name) || !chat_exists(name)) {
            SessionManager::instance().remove(name);
            res.status = 204;
        } else {
            res.status = 404;
        }
    });

    // ── Get session state ─────────────────────────────────────────────────────
    //
    // GET /chat/:name/agent
    // Returns the effective config for the session: agent name, model, tools,
    // mcp, skills, hooks, and generation parameters.
    svr.Get(R"(/chat/([^/]+)/agent)", [](const httplib::Request& req, httplib::Response& res) {
        set_cors(res);
        std::string chat_name = req.matches[1];
        res.set_content(session_agent_json(chat_name).dump(), "application/json");
    });

    // ── User input response ───────────────────────────────────────────────────
    //
    // POST /chat/:name/input
    // Body: {"id": "1", "choice": 0}
    // Unblocks a pending HTTP input channel or RunRegistry input request.
    // choice is the 0-based index of the selected option, or -1 to cancel.

    svr.Post(R"(/chat/([^/]+)/input)", [](const httplib::Request& req, httplib::Response& res) {
        set_cors(res);
        std::string chat_name = req.matches[1];

        json body;
        try {
            body = json::parse(req.body);
        } catch (...) {
            res.status = 400;
            res.set_content("bad json", "text/plain");
            return;
        }

        if (!body.contains("choice") || !body["choice"].is_number_integer()) {
            res.status = 400;
            res.set_content("missing integer 'choice'", "text/plain");
            return;
        }

        int choice = body["choice"].get<int>();
        std::string requested_id;
        if (body.contains("id") && body["id"].is_string())
            requested_id = body["id"].get<std::string>();

        std::optional<std::string> run_id;
        for (const auto& run : RunRegistry::instance().snapshot()) {
            bool waiting = run.status == "needs_input" || !run.input_prompt.empty() || !run.input_options.empty();
            if (run.chat_name != chat_name || !waiting)
                continue;
            if (run_id && requested_id.empty())
                continue;
            if (!requested_id.empty() && requested_id != run.run_id)
                continue;
            run_id = run.run_id;
            if (!requested_id.empty())
                break;
        }

        if (run_id && RunRegistry::instance().respond_input(*run_id, choice)) {
            res.set_content(R"({"ok":true})", "application/json");
            return;
        }

        res.status = 404;
        res.set_content("no pending input for this chat", "text/plain");
    });

    // ── Set / replace agent for a session ─────────────────────────────────────
    //
    // PUT /chat/:name/agent
    // Body: {"agent": "build"} | {"agent_md": "---\nmodel: ...\n---\n..."}
    svr.Put(R"(/chat/([^/]+)/agent)", [](const httplib::Request& req, httplib::Response& res) {
        set_cors(res);
        std::string chat_name = req.matches[1];

        json body;
        try {
            body = json::parse(req.body);
        } catch (...) {
            res.status = 400;
            res.set_content("bad json", "text/plain");
            return;
        }

        auto maybe = resolve_agent_from_request(body, load_session_cwd(chat_name));
        if (!maybe) {
            res.status = 400;
            res.set_content("provide 'agent' or 'agent_md'", "text/plain");
            return;
        }

        // Persist so GET /chats and later processes reflect the updated agent.
        nebula::runtime::configure_session_agent(chat_name, std::move(*maybe));
        res.set_content(R"({"ok":true})", "application/json");
    });

    // ── CORS preflight ────────────────────────────────────────────────────────
    svr.Options(".*", [](const httplib::Request&, httplib::Response& res) {
        set_cors(res);
        res.status = 204;
    });
}
