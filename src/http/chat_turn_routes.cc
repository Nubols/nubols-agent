#include "http/agent_request.hpp"
#include "http/command_view.hpp"
#include "http/http_server.hpp"
#include "http/response.hpp"
#include "http/route_groups.hpp"
#include "http/sse_encoder.hpp"
#include "remote/provider_discovery.hpp"
#include "runtime/configuration/configuration.hpp"
#include "runtime/execution/hook_order.hpp"
#include "runtime/execution/live_turn.hpp"
#include "runtime/execution/run_context.hpp"
#include "runtime/execution/run_service.hpp"
#include "runtime/execution/run_status_bus.hpp"
#include "runtime/execution/task_supervisor.hpp"
#include "session/chat_title.hpp"

using nebula::http::set_cors;

using nebula::http::cancel_chat_turn;
using nebula::http::cancel_registered_runs;

// Every turn is a RunRegistry run: a send ("http"), a queued message, a hook
// or a notice ("hook" and its sources). Stopping goes through the registry
// for all of them, as Ctrl+C does for the run the TUI shows.
bool nebula::http::cancel_chat_turn(const std::string& chat) {
    bool cancelled = false;
    for (const auto& run : RunRegistry::instance().snapshot())
        if (run.chat_name == chat && run.cancellable)
            cancelled = RunRegistry::instance().cancel(run.run_id) || cancelled;
    return cancelled;
}

bool nebula::http::cancel_registered_runs(const std::string& chat) {
    bool changed = false;
    for (const auto& run : RunRegistry::instance().snapshot()) {
        if (run.chat_name != chat)
            continue;

        if (run.cancellable)
            changed = RunRegistry::instance().cancel(run.run_id) || changed;
        else if (run.status == "needs_input" || !run.input_prompt.empty() || !run.input_options.empty())
            changed = RunRegistry::instance().respond_input(run.run_id, -1) || changed;
    }
    return changed;
}

static void start_http_title_task(const std::string& chat_name, const Session& session, const json& messages) {
    if (session.meta.kind == "subagent" || load_session_meta(chat_name).kind == "subagent")
        return;
    Session snapshot = session;
    TaskSupervisor::instance().start("title:" + chat_name, [chat_name, snapshot = std::move(snapshot), messages]() mutable {
        TitleResult title = generate_chat_title(snapshot, messages, &g_stop);
        if (title.status == "error" || title.name.empty())
            return;

        // The active turn owns chat_mutex for its full tool loop. Publish
        // the title before waiting to persist it so the sidebar can update
        // between tool calls and even when the user stops the response.
        // A title the user gave the chat meanwhile (Rename) wins.
        if (!load_session_meta(chat_name).display_name.empty())
            return;
        RunStatusBus::instance().publish({{"type", "chat_title"}, {"chat", chat_name}, {"display_name", title.name}});

        ChatLock guard(chat_name, [] {
            return g_stop.load();
        });
        if (!guard.owns_lock())
            return;
        if (!chat_exists(chat_name))
            return;

        const auto meta = update_session_meta(chat_name, [&](SessionMeta& current) {
            if (current.display_name.empty())
                current.display_name = title.name;
        });
        if (!meta)
            return;
        SessionManager::instance().set_meta(chat_name, *meta);
        if (!title.request_identity.empty())
            record_llm_request(chat_name, "title", title.status, title.usage.is_object() ? title.usage : json::object(), false,
                               messages.size(), title.error, title.request_identity);
    });
}

// Runtime channels retain events; the HTTP adapter encodes them with sse().

// ── Per-IP event stream tracker ───────────────────────────────────────────────
// Each /events connection has its own cursor. Heartbeats make disconnects
// observable so the httplib worker can be released without closing another
// client’s stream.

static std::mutex g_streams_mtx;
static std::unordered_map<std::string, std::shared_ptr<EventChannel>> g_active_streams;

static void stream_register(const std::string& ip, std::shared_ptr<EventChannel> bus) {
    std::lock_guard lock(g_streams_mtx);
    auto it = g_active_streams.find(ip);
    if (it != g_active_streams.end())
        it->second->finish(); // unblocks old pop() → frees its thread
    g_active_streams[ip] = std::move(bus);
}

static void stream_unregister(const std::string& ip, const std::shared_ptr<EventChannel>& bus) {
    std::lock_guard lock(g_streams_mtx);
    auto it = g_active_streams.find(ip);
    if (it != g_active_streams.end() && it->second == bus)
        g_active_streams.erase(it);
}

// ── Per-chat active turn pipe ─────────────────────────────────────────────────
// Tracks the EventChannel for any in-flight POST /chat/:name turn so that
// GET /chat/:name/stream can replay its event log to reconnecting clients.
// Registration / unregistration happen inside chat_mutex so at most one
// pipe per chat name is live at any time.

static std::mutex g_chat_pipes_mtx;
static std::unordered_map<std::string, std::shared_ptr<EventChannel>> g_chat_pipes;

static void chat_pipe_register(const std::string& name, std::shared_ptr<EventChannel> pipe) {
    std::lock_guard lock(g_chat_pipes_mtx);
    g_chat_pipes[name] = std::move(pipe);
}
static void chat_pipe_unregister(const std::string& name, const std::shared_ptr<EventChannel>& pipe) {
    std::lock_guard lock(g_chat_pipes_mtx);
    auto it = g_chat_pipes.find(name);
    if (it != g_chat_pipes.end() && it->second == pipe)
        g_chat_pipes.erase(it);
}
static std::shared_ptr<EventChannel> chat_pipe_get(const std::string& name) {
    std::lock_guard lock(g_chat_pipes_mtx);
    auto it = g_chat_pipes.find(name);
    return it != g_chat_pipes.end() ? it->second : nullptr;
}

void nebula::http::setup_chat_turn_routes(httplib::Server& svr, const std::shared_ptr<StreamSlots>& stream_slots) {
    // A filename change is explicit. Never rename a chat under an active
    // stream, and never apply a result to another turn with a reused name.
    svr.Post(R"(/chat/([^/]+)/title/apply)", [](const httplib::Request& req, httplib::Response& res) {
        set_cors(res);
        const std::string chat = req.matches[1];
        const auto body = json::parse(req.body, nullptr, false);
        if (!body.is_object() || !body.contains("request_id") || !body["request_id"].is_string() ||
            body["request_id"].get_ref<const std::string&>().empty()) {
            res.status = 400;
            return;
        }
        if (!chat_exists(chat)) {
            res.status = 404;
            return;
        }
        auto pending = [&] {
            res.status = 202;
            res.set_content(R"({"pending":true})", "application/json");
        };
        if (!nebula::runtime::filename_title_ready(chat))
            return pending();
        for (const auto& run : RunRegistry::instance().snapshot())
            if (run.chat_name == chat)
                return pending();
        ChatLock guard(chat, [] {
            return g_stop.load();
        });
        if (!guard.owns_lock()) {
            res.status = 503;
            return;
        }
        const auto key = nebula::runtime::apply_filename_title(chat, body["request_id"].get<std::string>());
        if (!key) {
            res.status = 409;
            res.set_content(R"({"error":"no_matching_title"})", "application/json");
            return;
        }
        if (*key != chat)
            RunStatusBus::instance().publish({{"type", "chat_renamed"}, {"previous", chat}, {"chat", *key}});
        res.set_content(json{{"chat", *key}, {"pending", false}}.dump(), "application/json");
    });

    // A snapshot must also work while the active turn owns the chat lock.
    svr.Post(R"(/chat/([^/]+)/commands/inspect)", [](const httplib::Request& req, httplib::Response& res) {
        set_cors(res);
        const std::string chat = req.matches[1];
        const json body = json::parse(req.body, nullptr, false);
        if (!body.is_object() || !body.contains("message") || !body["message"].is_string()) {
            res.status = 400;
            res.set_content("missing string 'message'", "text/plain");
            return;
        }
        if (!chat_exists(chat) && !(is_transient_chat(chat) && SessionManager::instance().get(chat))) {
            res.status = 404;
            res.set_content("chat not found", "text/plain");
            return;
        }
        const auto session = RunService::acquire_session(chat);
        RunContext context;
        context.session_name = chat;
        context.working_directory = session.cwd;
        RunContextScope scope(std::move(context));
        const std::string line = body.at("message");
        const auto result = nebula::runtime::inspect_session_command(chat, line);
        if (!result) {
            res.status = 400;
            res.set_content("expected a read-only built-in command", "text/plain");
            return;
        }
        std::string name;
        std::istringstream(line.substr(1)) >> name;
        res.set_header("Cache-Control", "no-store");
        res.set_content(http_command_result(*result, chat, name).dump(), "application/json");
    });

    // ── Hook event stream ─────────────────────────────────────────────────────
    //
    // GET /chat/:name/events
    // Long-lived SSE connection. The server pushes hook-triggered turn events
    // here so the frontend can display them without polling.
    //
    // Event types:
    //   {"type":"hook_start","hook":"<name>","trigger":"<source>"}
    //   {"type":"text","content":"..."}
    //   {"type":"thinking","content":"..."}
    //   {"type":"tool_call","name":"...","args":{...}}
    //   {"type":"tool_result","name":"...","result":{...}}
    //   {"type":"hook_end","hook":"<name>"}
    svr.Get(R"(/chat/([^/]+)/events)", [stream_slots](const httplib::Request& req, httplib::Response& res) {
        set_cors(res);
        auto slot = stream_slots->acquire(res);
        if (!slot)
            return;
        std::string chat_name = req.matches[1];
        std::string client_ip = req.remote_addr;
        auto bus = SessionManager::instance().event_bus(chat_name);
        const bool replay_tail = req.get_param_value("replay") == "tail";
        static std::atomic<unsigned long long> stream_seq{0};
        std::string stream_key = client_ip + ":" + std::to_string(++stream_seq);

        // Track each connection independently; multiple clients may subscribe
        // to the same chat event bus concurrently.
        stream_register(stream_key, bus);

        res.set_header("Cache-Control", "no-cache");
        res.set_header("X-Accel-Buffering", "no");
        res.set_header("X-Nubols-Replay-Policy", replay_tail ? "completed-tail" : "active-turn");
        res.set_chunked_content_provider(
            "text/event-stream",
            [bus, stream_key, slot, live = req.get_param_value("detail") == "live",
             reader = bus->subscribe(!replay_tail)](size_t, httplib::DataSink& sink) mutable -> bool {
                std::string event = next_chat_frame(*bus, *reader, live);
                if (event.empty()) {
                    stream_unregister(stream_key, bus);
                    sink.done();
                    return true; // bus finished or replaced by newer stream
                }
                if (!sink.write(event.data(), event.size())) {
                    stream_unregister(stream_key, bus);
                    return false; // client disconnected
                }
                return true;
            },
            [bus, stream_key](bool) {
                stream_unregister(stream_key, bus);
            });
    });

    // ── Send message — SSE streaming response ─────────────────────────────────
    //
    // POST /chat/:name
    // Body: {
    //   "message":  "user input",
    //   "agent":    "build",          // optional: name of .nubols/agents/<name>.md
    //   "agent_md": "---\n...\n---\n" // optional: inline agent definition
    // }
    // On first use, agent / agent_md sets the session config.
    // On subsequent messages the session already exists; agent fields are ignored.
    svr.Post(R"(/chat/([^/]+))", [stream_slots](const httplib::Request& req, httplib::Response& res) {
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

        if (!body.is_object() || !body.contains("message") || !body["message"].is_string() ||
            (body.contains("publish_transient") && !body["publish_transient"].is_boolean())) {
            res.status = 400;
            res.set_content("invalid message or publish_transient", "text/plain");
            return;
        }
        std::string expected_revision;
        if (body.contains("history_revision")) {
            if (!body["history_revision"].is_string() || body["history_revision"].get_ref<const std::string&>().empty() ||
                body.size() != 2 || is_transient_chat(chat_name)) {
                res.status = 400;
                res.set_content("revision-checked sends require a saved chat, message and nonempty history_revision", "text/plain");
                return;
            }
            expected_revision = body.at("history_revision");
        }
        const bool publish = body.value("publish_transient", false);
        const bool filename = publish && req.get_param_value("title") == "filename";
        if (publish) {
            // Configure the draft before sending it. Never implicitly recreate
            // an already published key, including on a second concurrent send.
            if (!is_transient_chat(chat_name) || body.size() != 2) {
                res.status = 400;
                res.set_content("expected a transient chat and message only", "text/plain");
                return;
            }
            if (!SessionManager::instance().get(chat_name)) {
                res.status = 404;
                res.set_content("transient chat not found", "text/plain");
                return;
            }
        }
        std::string message = body.value("message", "");
        if (message.empty()) {
            res.status = 400;
            res.set_content("missing 'message'", "text/plain");
            return;
        }

        auto slot = stream_slots->acquire(res);
        if (!slot)
            return;

        // A session may already exist before its first turn because metadata-only
        // endpoints (for example PUT /cwd) intentionally create it. The message
        // history, rather than the in-memory SessionManager entry, is therefore
        // the source of truth for whether this is the first user turn.
        // Validate the complete settings batch before creating or updating a session.
        bool is_first_turn = false;
        if (expected_revision.empty())
            is_first_turn = load_chat(chat_name).empty();
        else {
            const auto snapshot = load_chat_snapshot(chat_name);
            if (snapshot.revision == "missing" || snapshot.revision != expected_revision) {
                res.status = 409;
                res.set_content(R"({"error":"history_conflict"})", "application/json");
                return;
            }
            is_first_turn = snapshot.messages.empty();
        }
        if (!publish) {
            json settings = json::object();
            if (is_first_turn)
                for (const auto* key : {"security_mode", "reasoning_effort", "model"})
                    if (body.contains(key)) {
                        if (const auto error = nebula::runtime::validate_configuration_setting(key, body[key]); !error.empty()) {
                            res.status = 400;
                            res.set_content(json{{"error", error}}.dump(), "application/json");
                            return;
                        }
                        settings[key] = body[key];
                    }
            const auto selected = settings.contains("model") && settings["model"] != "default"
                                      ? resolve_runtime_model(settings["model"].get<std::string>())
                                      : RuntimeModelInfo{};
            auto maybe_agent = resolve_agent_from_request(body, load_session_cwd(chat_name));
            SessionManager::instance().get_or_create(chat_name, maybe_agent);
            if (is_first_turn && maybe_agent)
                nebula::runtime::configure_session_agent(chat_name, *maybe_agent);
            if (settings.contains("model")) {
                nebula::runtime::configure_model_selection(chat_name, selected.provider, selected.url, selected.slug);
                settings.erase("model");
            }
            if (!settings.empty()) {
                const auto configured = nebula::runtime::configure_session(chat_name, settings);
                if (configured.contains("error")) {
                    res.status = 400;
                    res.set_content(configured.dump(), "application/json");
                    return;
                }
            }
        }

        auto pipe = std::make_shared<EventChannel>();
        auto stream_reader = pipe->subscribe();
        auto chat_mtx = chat_mutex(chat_name);

        if (body.contains("replace_last_user") && !body["replace_last_user"].is_string()) {
            res.status = 400;
            res.set_content("replace_last_user must contain the original user message", "text/plain");
            return;
        }
        const std::string replacement_original = body.value("replace_last_user", "");
        json replacement_identity = json::object();
        if (!replacement_original.empty()) {
            if (!body.contains("replace_last_user_index") || !body["replace_last_user_index"].is_number_unsigned() ||
                !body.contains("replace_last_user_created_at_ms") ||
                (!body["replace_last_user_created_at_ms"].is_null() && !body["replace_last_user_created_at_ms"].is_number_integer()) ||
                !body.contains("replace_last_user_request_id") ||
                (!body["replace_last_user_request_id"].is_null() && !body["replace_last_user_request_id"].is_string())) {
                res.status = 400;
                res.set_content("The original user message index and timestamp are required", "text/plain");
                return;
            }
            replacement_identity = {{"index", body["replace_last_user_index"]},
                                    {"created_at_ms", body["replace_last_user_created_at_ms"]},
                                    {"request_id", body["replace_last_user_request_id"]}};
            cancel_registered_runs(chat_name);
        }

        auto cancel = std::make_shared<std::atomic<bool>>(false);
        bool started = TaskSupervisor::instance().start("http:" + chat_name, [pipe, chat_mtx, chat_name, message, cancel,
                                                                              is_first_turn, replacement_original,
                                                                              replacement_identity, publish, filename,
                                                                              expected_revision]() mutable {
            std::string live_id;
            try {
                std::string published_revision;
                if (publish) {
                    ChatLock guard(chat_name);
                    if (!SessionManager::instance().get(chat_name))
                        throw ChatHistoryConflict();
                    const auto key = local_chat_title(message);
                    auto initial = load_chat(chat_name);
                    initial.push_back({{"role", "user"}, {"content", message}, {"created_at_ms", message_timestamp_ms()}});
                    published_revision = nebula::runtime::publish_transient_session(chat_name, key, initial);
                    chat_name = key;
                    chat_mtx = chat_mutex(chat_name);
                    pipe->push({{"type", "chat_published"}, {"chat", chat_name}});
                }
                RunService run(chat_name, "http", "User message", "", cancel);
                if (!run.acquire_lock_until(
                        [&] {
                            return cancel->load() || g_stop.load();
                        },
                        chat_mtx)) {
                    cancel->store(true);
                    pipe->push({{"type", "status"}, {"status", "stopped"}});
                    pipe->push({{"type", "stream_end"}});
                    pipe->finish();
                    return;
                }
                if (!is_first_turn && !chat_exists(chat_name))
                    throw ChatHistoryConflict();
                chat_pipe_register(chat_name, pipe); // expose pipe while turn is running

                Session session = run.session();

                json messages = run.load_history();
                // Admission can race a turn holding the chat lock. Recheck
                // before dispatching even a command with side effects.
                if ((!expected_revision.empty() && run.history_revision() != expected_revision) ||
                    (publish && run.history_revision() != published_revision))
                    throw ChatHistoryConflict();
                if (!replacement_original.empty()) {
                    auto popped = pop_last_user_turn(chat_name, replacement_original, replacement_identity);
                    run.expect_history_revision(popped.revision);
                    messages = std::move(popped.messages);
                }
                bool command_runs_agent = false;
                auto publish_user_checkpoint = [&] {
                    for (size_t index = messages.size(); index > 0; --index) {
                        auto& user = messages[index - 1];
                        if (user.value("role", "") == "user") {
                            if (!user.contains("created_at_ms"))
                                user["created_at_ms"] = message_timestamp_ms();
                            user["request_id"] = run.id();
                            run.save(messages);
                            if (!replacement_original.empty()) {
                                // The summary may cover the replaced turn; cleared
                                // outputs before it stay cleared (same cached prefix).
                                const json previous = load_session_compaction(chat_name);
                                json kept = json::object();
                                if (previous.value("pruned_through", -1) >= 0 &&
                                    previous.value("pruned_through", -1) < static_cast<int>(index) - 1)
                                    kept["pruned_through"] = previous["pruned_through"];
                                save_session_compaction(chat_name, kept);
                            }
                            pipe->push({{"type", "user_accepted"},
                                        {"message_index", index - 1},
                                        {"created_at_ms", user["created_at_ms"]},
                                        {"request_id", user["request_id"]}});
                            return;
                        }
                    }
                };
                if (!publish && nebula::runtime::is_command_line(message)) {
                    std::istringstream command_input(message.substr(1));
                    std::string command_name;
                    command_input >> command_name;
                    const bool manual_compact = command_name == "compact";
                    if (manual_compact)
                        pipe->push({{"type", "compaction_start"}});
                    const json compact_before = load_session_compaction(chat_name);
                    auto result = nebula::runtime::dispatch_session_command(chat_name, message, messages, cancel.get());
                    if (!result.run_agent) {
                        messages.push_back({{"role", "user"},
                                            {"content", message},
                                            {"command_input", true},
                                            {"created_at_ms", message_timestamp_ms()}});
                        const json compact_after = load_session_compaction(chat_name);
                        if (compaction_summary_changed(compact_before, compact_after)) {
                            messages.push_back({{"role", "event"},
                                                {"event", "compaction"},
                                                {"content", "Context compacted"},
                                                {"created_at_ms", message_timestamp_ms()}});
                            pipe->push({{"type", "compaction"}, {"content", "Context compacted"}});
                        } else {
                            if (manual_compact)
                                pipe->push({{"type", "compaction_end"}});
                            json entry = http_command_result(result, chat_name, command_name);
                            pipe->push(entry);
                            entry.erase("type");
                            entry["role"] = "command";
                            entry["created_at_ms"] = message_timestamp_ms();
                            messages.push_back(std::move(entry));
                        }
                        publish_user_checkpoint();
                        pipe->push({{"type", "stream_end"}});
                        pipe->finish();
                        chat_pipe_unregister(chat_name, pipe);
                        run.finish("done");
                        return;
                    }
                    if (result.data.contains("execution"))
                        pipe->push(http_command_result(result, chat_name, command_name));
                    command_runs_agent = result.run_agent;
                    if (result.run_agent)
                        messages.push_back({{"role", "user"}, {"content", result.user_message}});
                }
                if (!publish && !command_runs_agent) {
                    messages.push_back({{"role", "user"}, {"content", message}, {"created_at_ms", message_timestamp_ms()}});
                }
                publish_user_checkpoint(); // atomic replacement before inference starts
                if (filename)
                    nebula::runtime::start_filename_title(session, messages, run.id());
                else if (is_first_turn)
                    start_http_title_task(chat_name, session, messages);

                live_id = run.id();
                RunCallbacks cbs = start_live_turn(pipe, live_id, messages.size());
                cbs.on_user_input = [&](const std::string& prompt, const std::vector<std::string>& options) -> int {
                    // The run id lets POST /chat/:name/input address this
                    // prompt. Input requests intentionally have no timeout.
                    const int chosen = RunRegistry::instance().request_input(run.id(), prompt, options, cancel.get(), [&] {
                        pipe->push({{"type", "user_input"}, {"id", run.id()}, {"prompt", prompt}, {"options", options}});
                    });
                    RunRegistry::instance().clear_input(run.id());
                    RunRegistry::instance().set_status(run.id(), "thinking");
                    return chosen;
                };

                const json compact_before_turn = load_session_compaction(chat_name);
                TurnRequest request = run.prepare(messages, session, cancel.get(), std::move(cbs));
                bool auto_compaction_started = false;
                request.on_compaction_start = [&] {
                    auto_compaction_started = true;
                    pipe->push({{"type", "compaction_start"}});
                };
                const TurnResult outcome = run.execute(std::move(request));

                const json compact_after_turn = load_session_compaction(chat_name);
                if (compaction_summary_changed(compact_before_turn, compact_after_turn)) {
                    messages.push_back({{"role", "event"},
                                        {"event", "compaction"},
                                        {"content", "Context compacted"},
                                        {"created_at_ms", message_timestamp_ms()}});
                    pipe->push({{"type", "compaction"}, {"content", "Context compacted"}});
                } else if (auto_compaction_started) {
                    pipe->push({{"type", "compaction_end"}});
                }

                run.save(messages);
                if (outcome.status == TurnStatus::Failed)
                    pipe->push(
                        {{"type", "status"}, {"status", "failed"}, {"error_code", outcome.error_code}, {"message", outcome.error}});
                else if (cancel->load())
                    pipe->push({{"type", "status"}, {"status", "stopped"}});
                end_live_turn(*pipe, live_id, outcome);
                pipe->push({{"type", "stream_end"}});
                pipe->finish();
                chat_pipe_unregister(chat_name, pipe); // remove before releasing mutex
                run.finish(outcome);
            } catch (const std::exception& error) {
                const std::string code = dynamic_cast<const ChatHistoryConflict*>(&error) ? "history_conflict" : "runtime_exception";
                if (!live_id.empty())
                    end_live_turn(*pipe, live_id, {TurnStatus::Failed, code, error.what()});
                pipe->push({{"type", "error"}, {"error_code", code}, {"message", error.what()}});
                pipe->push({{"type", "status"}, {"status", "failed"}, {"error_code", code}});
                pipe->push({{"type", "stream_end"}});
                pipe->finish();
                chat_pipe_unregister(chat_name, pipe);
            }
        });
        if (!started) {
            pipe->push({{"type", "error"}, {"message", "server is shutting down"}});
            pipe->push({{"type", "stream_end"}});
            pipe->finish();
        }

        res.set_header("Cache-Control", "no-cache");
        res.set_header("X-Accel-Buffering", "no");

        res.set_chunked_content_provider("text/event-stream",
                                         [pipe, slot, live = req.get_param_value("detail") == "live",
                                          reader = stream_reader](size_t, httplib::DataSink& sink) mutable -> bool {
                                             std::string event = next_chat_frame(*pipe, *reader, live);
                                             if (event.empty()) {
                                                 sink.done();
                                                 return true;
                                             }
                                             return sink.write(event.data(), event.size());
                                         });
    });

    // ── Reconnect to active turn stream ───────────────────────────────────────
    //
    // GET /chat/:name/stream
    // If a POST /chat/:name turn is in progress, returns an SSE stream that
    // replays every event from the start of that turn (cursor = 0) so a
    // client that switched away can rebuild the assistant message on return.
    // Returns 204 if no active turn exists for this chat.
    svr.Get(R"(/chat/([^/]+)/stream)", [stream_slots](const httplib::Request& req, httplib::Response& res) {
        set_cors(res);
        std::string chat_name = req.matches[1];
        auto pipe = chat_pipe_get(chat_name);
        if (!pipe) {
            res.status = 204;
            return;
        }
        auto slot = stream_slots->acquire(res);
        if (!slot)
            return;
        res.set_header("Cache-Control", "no-cache");
        res.set_header("X-Accel-Buffering", "no");
        res.set_chunked_content_provider("text/event-stream",
                                         [pipe, slot, live = req.get_param_value("detail") == "live",
                                          reader = pipe->subscribe()](size_t, httplib::DataSink& sink) mutable -> bool {
                                             std::string event = next_chat_frame(*pipe, *reader, live);
                                             if (event.empty()) {
                                                 sink.done();
                                                 return true;
                                             }
                                             return sink.write(event.data(), event.size());
                                         });
    });
}
