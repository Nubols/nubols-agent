#include "agent/runner.hpp"
#include "agent/context.hpp"
#include "agent/provider_factory.hpp"
#include "agent/tool_executor.hpp"
#include "config/config.hpp"
#include "runtime/configuration/capabilities.hpp"
#include "runtime/execution/job_budget.hpp"
#include "runtime/execution/run_context.hpp"
#include "runtime/execution/run_registry.hpp"
#include "runtime/execution/session_notices.hpp"
#include "runtime/execution/steering.hpp"
#include "runtime/harness_messages.hpp"
#include "runtime/usage/usage.hpp"
#include "session/ask_first.hpp"
#include "session/session.hpp"
#include "session/session_manager.hpp"
#include "tools/registry.hpp"
#include "util/debug_log.hpp"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <condition_variable>
#include <cstdlib>
#include <filesystem>
#include <iomanip>
#include <iostream>
#include <map>
#include <mutex>
#include <sstream>
#include <thread>
#include <vector>

namespace {

// How a failed turn's error reads in the chat. A provider's JSON body
// ("HTTP 429: {...}") is shown pretty-printed after the one-line summary:
// a fenced JSON block for Markdown chats, indented JSON for terminals.
std::string error_display(const std::string& detail, bool markdown) {
    const bool quota = detail.rfind("429: monthly quota exhausted", 0) == 0;
    std::string summary = detail, body;
    const auto start = detail.find_first_of("{[");
    if (start != std::string::npos) {
        const auto parsed = json::parse(detail.substr(start), nullptr, false);
        if (!parsed.is_discarded() && (parsed.is_object() || parsed.is_array())) {
            summary = detail.substr(0, start);
            while (!summary.empty() && (summary.back() == ' ' || summary.back() == ':' || summary.back() == '\n'))
                summary.pop_back();
            body = parsed.dump(2, ' ', false, json::error_handler_t::replace);
        }
    }
    std::string out = markdown ? (quota ? "**" + summary + "**" : "[error] " + summary) : summary;
    if (!body.empty())
        out += markdown ? "\n```json\n" + body + "\n```" : "\n" + body;
    return out + (markdown ? "\n" : "");
}

constexpr auto kDraftCheckpointInterval = std::chrono::seconds(3);

// The same stop flag reaches provider streams and cancellable tools.
class RunDeadline {
public:
    RunDeadline(int seconds, std::atomic<bool>* stop) {
        if (seconds <= 0)
            return;
        worker_ = std::thread([this, seconds, stop] {
            std::unique_lock<std::mutex> lock(mutex_);
            if (!cv_.wait_for(lock, std::chrono::seconds(seconds), [&] {
                    return done_;
                })) {
                expired.store(true);
                stop->store(true);
            }
        });
    }
    ~RunDeadline() {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            done_ = true;
        }
        cv_.notify_all();
        if (worker_.joinable())
            worker_.join();
    }
    std::atomic<bool> expired{false};

private:
    std::mutex mutex_;
    std::condition_variable cv_;
    bool done_ = false;
    std::thread worker_;
};

class BudgetErrorSource : public EventSource {
public:
    std::optional<Event> next() override {
        if (sent_)
            return std::nullopt;
        sent_ = true;
        return Event::error_event("Compaction reached the run budget");
    }

private:
    bool sent_ = false;
};

bool legacy_retryable_provider_error(const std::string& error) {
    std::string lower;
    lower.reserve(error.size());
    std::transform(error.begin(), error.end(), std::back_inserter(lower), [](unsigned char ch) {
        return static_cast<char>(std::tolower(ch));
    });

    // libcurl transport failures happen before the provider can accept the
    // request, so retrying cannot duplicate model output or tool execution.
    if (lower.rfind("curl:", 0) == 0)
        return true;

    // Retry only HTTP statuses that are conventionally transient. Authentication,
    // validation, and context errors must be returned immediately.
    return lower.rfind("http 408:", 0) == 0 || lower.rfind("http 429:", 0) == 0 || lower.rfind("http 500:", 0) == 0 ||
           lower.rfind("http 502:", 0) == 0 || lower.rfind("http 503:", 0) == 0 || lower.rfind("http 504:", 0) == 0;
}

// Stops one model request when the run is cancelled or a message is steered
// into the chat's turn. Providers watch `stop`; finish() reports a steer cut.
class RequestInterrupt {
public:
    std::atomic<bool> stop{false};

    RequestInterrupt(std::atomic<bool>* run_stop, const std::string& chat) {
        watcher_ = std::thread([this, run_stop, chat] {
            std::unique_lock lock(mutex_);
            while (!done_) {
                if (run_stop && run_stop->load()) {
                    stop = true;
                    return;
                }
                if (!chat.empty() && nebula::runtime::steering_pending(chat)) {
                    steered_ = true;
                    stop = true;
                    return;
                }
                changed_.wait_for(lock, std::chrono::milliseconds(50));
            }
        });
    }
    RequestInterrupt(const RequestInterrupt&) = delete;
    RequestInterrupt& operator=(const RequestInterrupt&) = delete;
    ~RequestInterrupt() {
        finish();
    }

    // Ends the watch; true when the request was cut for a steered message.
    bool finish() {
        {
            std::lock_guard lock(mutex_);
            done_ = true;
        }
        changed_.notify_all();
        if (watcher_.joinable())
            watcher_.join();
        return steered_;
    }

private:
    std::mutex mutex_;
    std::condition_variable changed_;
    bool done_ = false;
    bool steered_ = false;
    std::thread watcher_;
};

bool wait_for_retry(std::chrono::milliseconds delay, std::atomic<bool>* stop_flag) {
    constexpr auto kPollInterval = std::chrono::milliseconds(50);
    const auto deadline = std::chrono::steady_clock::now() + delay;
    while (std::chrono::steady_clock::now() < deadline) {
        if (stop_flag && stop_flag->load())
            return false;
        const auto remaining = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - std::chrono::steady_clock::now());
        std::this_thread::sleep_for(std::min(kPollInterval, remaining));
    }
    return !(stop_flag && stop_flag->load());
}

std::string grouped_number(long long value) {
    std::string digits = std::to_string(value);
    for (int at = static_cast<int>(digits.size()) - 3; at > 0; at -= 3)
        digits.insert(static_cast<size_t>(at), ",");
    return digits;
}

std::string minutes_text(double seconds) {
    const long long minutes = static_cast<long long>((seconds + 59) / 60);
    return std::to_string(minutes) + (minutes == 1 ? " minute" : " minutes");
}

std::string elapsed_text(long long seconds) {
    if (seconds < 60)
        return std::to_string(seconds) + "s";
    return std::to_string(seconds / 60) + "m " + std::to_string(seconds % 60) + "s";
}

long long usage_number(const json& usage, const char* key) {
    const auto found = usage.find(key);
    return found != usage.end() && found->is_number_integer() ? found->get<long long>() : 0;
}

// Cached input tokens, from Anthropic's or OpenAI's usage shape.
long long cached_input_tokens(const json& usage) {
    long long cached = usage_number(usage, "cache_read_input_tokens");
    for (const char* details : {"prompt_tokens_details", "input_tokens_details"})
        if (usage.contains(details) && usage[details].is_object())
            cached += usage_number(usage[details], "cached_tokens");
    return cached;
}

std::string joined_list(const std::vector<std::string>& parts) {
    std::string text;
    for (size_t index = 0; index < parts.size(); ++index) {
        if (index > 0)
            text += index + 1 == parts.size() ? " and " : ", ";
        text += parts[index];
    }
    return text;
}

} // namespace

TurnResult run_turn(TurnRequest turn) {
    const std::string& url = turn.url;
    const std::string& system_prompt = turn.system_prompt;
    json& messages = turn.messages;
    const json& tools_json = turn.tools_json;
    std::atomic<bool> local_stop{false};
    std::atomic<bool>* stop_flag = turn.stop_flag ? turn.stop_flag : &local_stop;
    RunCallbacks& cbs = turn.callbacks;
    const std::string& session_name = turn.session_name;
    const std::string& run_id = turn.run_id;
    const std::string& usage_purpose = turn.usage_purpose;
    const bool update_context_usage = turn.update_context_usage;
    const bool use_compaction = turn.use_compaction;
    // /config "Hide thinking": the model still reasons; nothing shows it.
    const bool hide_thinking = load_config().value("hide_thinking", false);

    JobStopScope job_stop(turn.job_budget, stop_flag);
    RunContext context;
    context.job_budget = turn.job_budget;
    context.session_name = session_name;
    context.run_id = run_id;
    context.usage_purpose = usage_purpose;
    context.update_context_usage = update_context_usage;
    context.use_compaction = use_compaction;
    context.stop_flag = stop_flag;
    if (!session_name.empty()) {
        if (auto session = SessionManager::instance().get(session_name)) {
            const std::string resolved_cwd = load_session_cwd(session_name);
            context.security_mode = session->security_mode;
            if (context.security_mode == SecurityMode::Full && nebula::session::asks_first(session_name))
                context.security_mode = SecurityMode::Default;
            context.working_directory = resolved_cwd;
            context.workspace_root = resolved_cwd.empty() ? session->workspace_root : resolved_cwd;
            std::error_code path_error;
            const auto relative = std::filesystem::relative(context.workspace_root, session->workspace_root, path_error);
            const bool in_workspace = !path_error && !relative.empty() && !relative.is_absolute() && *relative.begin() != "..";
            // Outside-workspace CWDs remain supported without attempting to
            // record their edits in a ledger that rejects those paths.
            context.change_ledger_root = in_workspace ? session->workspace_root : context.workspace_root;
        }
    }
    if (context.workspace_root.empty())
        context.workspace_root = nebula_workspace_root();
    if (context.change_ledger_root.empty())
        context.change_ledger_root = nebula_workspace_root();
    if (context.working_directory.empty())
        context.working_directory = context.workspace_root;

    // Make an input callback available to tools (e.g. bash) that have their
    // own safety prompting logic. In background runs this must publish
    // needs_input, otherwise /chats only sees "Running <tool>" while the run is
    // actually blocked on a human decision.
    if (cbs.on_user_input) {
        context.input_fn = cbs.on_user_input;
    } else if (!run_id.empty()) {
        context.input_fn = [run_id, stop_flag, cwd = context.working_directory](const std::string& prompt,
                                                                                const std::vector<std::string>& options) {
            return RunRegistry::instance().request_input(run_id, prompt + "\nDirectory: " + cwd, options, stop_flag);
        };
    }
    context.track_project_rules = turn.use_session_overrides && !session_name.empty();
    RunContextScope run_context(std::move(context));

    const json config = load_config();
    // Turns have no request cap unless NUBOLS_RUN_MAX_REQUESTS sets one; the
    // time, repetition and cost bounds still apply. Batch jobs keep their own cap.
    const char* request_cap = std::getenv("NUBOLS_RUN_MAX_REQUESTS");
    const int max_requests = turn.max_requests >= 0        ? turn.max_requests
                             : request_cap && *request_cap ? std::max(0, std::atoi(request_cap))
                                                           : 0;
    // Likewise no time limit unless NUBOLS_RUN_MAX_SECONDS or run_max_seconds
    // sets one; batch jobs pass their own deadline.
    const char* time_cap = std::getenv("NUBOLS_RUN_MAX_SECONDS");
    const int max_seconds = turn.max_seconds >= 0   ? turn.max_seconds
                            : time_cap && *time_cap ? std::max(0, std::atoi(time_cap))
                                                    : config.value("run_max_seconds", 0);
    const auto budget_session = SessionManager::instance().get(session_name);
    const bool budget_enabled = budget_session && budget_session->token_budget_enabled
                                    ? *budget_session->token_budget_enabled
                                    : config.value("run_token_budget_enabled", false);
    const long long configured_budget = budget_session && budget_session->token_budget_tokens
                                            ? *budget_session->token_budget_tokens
                                            : config.value("run_max_total_tokens", 1000000LL);
    const long long max_tokens =
        turn.max_total_tokens < 0 ? (budget_enabled ? std::clamp(configured_budget, 50000LL, 5000000LL) : 0) : turn.max_total_tokens;
    const int max_repeated = turn.max_repeated_results < 0 ? config.value("run_max_repeated_results", 3) : turn.max_repeated_results;
    // Dollar limits count estimated API cost only; subscription and local
    // requests are free here. The daily total is read once per run, so other
    // sessions' spend is seen at their next run.
    auto dollars = [&](const char* key) {
        const auto found = config.find(key);
        return found != config.end() && found->is_number() && found->get<double>() > 0 ? found->get<double>() : 0.0;
    };
    const double max_run_cost = dollars("run_max_cost_usd");
    const double max_daily_cost = dollars("daily_max_cost_usd");
    const double spent_before_run = max_daily_cost > 0 ? nebula::runtime::usage_cost_today() : 0.0;
    double run_cost = 0;
    auto usd = [](double value) {
        std::ostringstream text;
        text << std::fixed << std::setprecision(value < 1 ? 4 : 2) << "$" << value;
        return text.str();
    };
    RunDeadline deadline(max_seconds, stop_flag);
    const auto run_started = std::chrono::steady_clock::now();
    bool limit_warned = false;
    // For the status line stored after each step.
    long long run_input_tokens = 0, run_cached_tokens = 0, run_output_tokens = 0, context_tokens = -1;
    bool run_cost_known = false;
    int requests = 0;
    long long tokens = 0;
    std::map<std::string, std::pair<std::string, int>> repeated;
    auto checkpoint = [&] {
        if (turn.checkpoint)
            turn.checkpoint(messages);
        // Persistence belongs to the runtime owner, which captures the draft
        // revision before work starts. Scratch/report turns need no writer.
    };
    auto fail = [&](const std::string& code, const std::string& detail, const std::string& provider_setup = "") {
        if (cbs.on_error_event)
            cbs.on_error_event(error_display(detail, false), error_display(detail, true), provider_setup);
        else if (cbs.on_error)
            cbs.on_error(error_display(detail, false), provider_setup);
        else if (cbs.on_text)
            cbs.on_text(error_display(detail, true));
        // A saved run keeps why it stopped (a provider's quota error, a
        // budget), so every later view of the chat shows it, not only the
        // live stream. The model never sees this entry.
        if (turn.checkpoint)
            messages.push_back({{"role", "event"},
                                {"event", "run_error"},
                                {"error_code", code},
                                {"content", detail},
                                {"created_at_ms", message_timestamp_ms()}});
        if (turn.checkpoint && !provider_setup.empty())
            messages.back()["provider_setup"] = provider_setup;
        checkpoint();
        return TurnResult{TurnStatus::Failed, code, detail};
    };
    // Tell the model the run's limits with the message that starts it, so it
    // plans around them; the note is stored with that message, so it stays in
    // the cached history instead of changing every request.
    {
        std::vector<std::string> limits;
        if (max_seconds > 0)
            limits.push_back(minutes_text(max_seconds));
        if (max_tokens > 0)
            limits.push_back(grouped_number(max_tokens) + " tokens");
        if (max_run_cost > 0)
            limits.push_back(usd(max_run_cost) + " of estimated API cost");
        if (max_daily_cost > 0)
            limits.push_back(usd(std::max(0.0, max_daily_cost - spent_before_run)) + " left of today's spend limit");
        if (max_requests > 0)
            limits.push_back(grouped_number(max_requests) + " model requests");
        if (!limits.empty() && !messages.empty() && messages.back().value("role", "") == "user" &&
            messages.back().value("content", json()).is_string()) {
            auto& opening = messages.back();
            const auto note = nebula::harness::run_limits_note(joined_list(limits));
            const auto existing = opening.value("harness", json());
            const std::string previous = existing.is_string() ? existing.get<std::string>() : "";
            // A run resumed after a restart starts from the same message: note it once.
            if (previous.find("This run has limits:") == std::string::npos)
                opening["harness"] = previous.empty() ? note : previous + "\n\n" + note;
        }
    }
    auto time_limit = [&] {
        const int minutes = (max_seconds + 59) / 60;
        return fail("time_budget", "Run paused: it reached its time limit of " + std::to_string(minutes) +
                                       (minutes == 1 ? " minute" : " minutes") +
                                       " (NUBOLS_RUN_MAX_SECONDS or run_max_seconds). Its work is saved; send a message to "
                                       "continue.");
    };
    checkpoint();
    int provider_retry_attempt = 0;
    json anthropic_replay = json::object();
    std::string replay_route;
    json signed_prefix = json::array();
    json signed_tools;
    std::string signed_system;
    size_t signed_history_size = 0;

    auto absorb_steering = [&]() -> bool {
        if (session_name.empty())
            return false;
        auto steered = nebula::runtime::take_steering_messages(session_name);
        for (auto& message : steered) {
            if (cbs.on_steer)
                cbs.on_steer(message);
            messages.push_back(std::move(message));
        }
        if (!steered.empty())
            checkpoint();
        return !steered.empty();
    };

    while (true) {
        if (deadline.expired.load())
            return time_limit();
        if (stop_flag->load())
            return {TurnStatus::Cancelled};
        if (max_requests > 0 && requests >= max_requests)
            return fail("request_budget", "Run paused: model request budget reached. Send a message to continue.");
        if (max_tokens > 0 && tokens >= max_tokens)
            return fail("token_budget", "Run paused: token budget reached. Send a message to continue.");
        if (max_run_cost > 0 && run_cost >= max_run_cost)
            return fail("cost_budget", "Run paused: this run spent " + usd(run_cost) + ", reaching run_max_cost_usd (" +
                                           usd(max_run_cost) + "). Send a message to continue.");
        if (max_daily_cost > 0 && spent_before_run + run_cost >= max_daily_cost)
            return fail("daily_cost_budget", "Daily spend limit reached: " + usd(spent_before_run + run_cost) +
                                                 " of daily_max_cost_usd (" + usd(max_daily_cost) +
                                                 ") spent today. Raise the limit or wait until tomorrow.");
        if (turn.on_before_request) {
            turn.on_before_request(messages);
            checkpoint();
        }
        // Background terminals and subagents that finished while this turn
        // ran: tell the model before its next step instead of starting a turn.
        if (!session_name.empty()) {
            auto notices = take_session_notices(session_name);
            for (auto& notice : notices) {
                notice["created_at_ms"] = message_timestamp_ms();
                if (cbs.on_notice)
                    cbs.on_notice(notice);
                messages.push_back(std::move(notice));
            }
            if (!notices.empty())
                checkpoint();
        }
        // Messages the user sent while this turn ran join it here, before the
        // next model request; running tools were never stopped for them.
        absorb_steering();
        // Re-read from the live session on every LLM request so that a
        // set_agent call within a turn takes effect immediately (model override
        // already does this in build_openai_request).
        // Resolve live overrides before copying fallback tool schemas. A live
        // session replaces both fields, so cloning the fallback first retains
        // needless allocator pages under concurrent requests.
        std::string request_model = config_get_model();
        std::string live_system;
        json live_tools;
        {
            const auto live_session = !session_name.empty() ? SessionManager::instance().get(session_name) : std::nullopt;
            if (live_session)
                request_model = live_session->effective_model();
            std::vector<nebula::runtime::CapabilityRule> request_rules;
            live_system =
                turn.use_session_overrides && live_session ? live_session->effective_system_prompt(&request_rules) : system_prompt;
            run_context.context().delivered_project_rules.clear();
            run_context.context().replan_for_rules = false;
            for (const auto& rule : request_rules)
                if (rule.source.kind == "project")
                    run_context.context().delivered_project_rules[rule.source.path] = rule.revision;
            live_tools = turn.use_session_overrides && live_session ? live_session->effective_tools_json() : tools_json;
        } // Release the resolution snapshot before waiting for provider output.

        const std::string provider = effective_provider_for_session(session_name);
        const auto route_identity = provider + "\n" + url + "\n" + request_model;
        if (route_identity != replay_route) {
            replay_route = route_identity;
            anthropic_replay.clear();
            signed_prefix.clear();
        }
        // A signed Anthropic tool continuation must retain its request prefix.
        if (use_compaction && !session_name.empty() && signed_prefix.empty()) {
            ProviderSourceFactory summarize = [&](const std::string& provider, const std::string& endpoint, const json& request,
                                                  std::atomic<bool>* cancelled) -> std::unique_ptr<EventSource> {
                if ((max_requests > 0 && requests >= max_requests) || (max_tokens > 0 && tokens >= max_tokens) || cancelled->load())
                    return std::make_unique<BudgetErrorSource>();
                if (turn.source_factory && turn.job_budget && !turn.job_budget->reserve_request())
                    return nullptr;
                ++requests;
                tokens += estimate_request_tokens(request["messages"], request.value("system", ""), request["tools"]) +
                          request.value("max_tokens", 2048);
                return turn.source_factory ? turn.source_factory(provider, endpoint, request, cancelled)
                                           : make_provider_source(provider, endpoint, request, cancelled);
            };
            bool compaction_started = false;
            const bool compacted = auto_compact_if_needed(
                session_name, messages,
                [&] {
                    compaction_started = true;
                    if (turn.on_compaction_start)
                        turn.on_compaction_start();
                },
                summarize, stop_flag);
            // The transcript marks where the context was compacted, before the
            // reply that follows it, and the adapters learn it ended now.
            if (compacted) {
                messages.push_back({{"role", "event"},
                                    {"event", "compaction"},
                                    {"content", "Context compacted"},
                                    {"created_at_ms", message_timestamp_ms()}});
                checkpoint();
                if (turn.checkpoint)
                    omit_summarized_messages(session_name, messages);
            }
            if (compaction_started && turn.on_compaction_end)
                turn.on_compaction_end(compacted);
            if (deadline.expired.load())
                return time_limit();
            if (stop_flag->load())
                return {TurnStatus::Cancelled};
            if (max_requests > 0 && requests >= max_requests)
                return fail("request_budget", "Run paused: model request budget reached.");
            if (max_tokens > 0 && tokens >= max_tokens)
                return fail("token_budget", "Run paused: token budget reached.");
        }
        json request_messages = session_name.empty() || !use_compaction ? project_messages_for_model(messages)
                                                                        : effective_messages_for_session(session_name, messages);
        if (!signed_prefix.empty()) {
            if (live_system != signed_system || live_tools != signed_tools || messages.size() < signed_history_size)
                return fail("provider_context_changed",
                            "Claude's tool continuation changed its signed context. Send a new message to continue.");
            // The normal projection can deduplicate older tool results after a new read.
            // Keep the exact prior projection and only project the newly appended messages.
            auto tail = json::array();
            for (size_t index = signed_history_size; index < messages.size(); ++index)
                tail.push_back(messages[index]);
            request_messages = signed_prefix;
            for (auto& message : project_messages_for_model(tail))
                request_messages.push_back(std::move(message));
        }
        request_messages = durable_chat_messages(request_messages);
        // Once a run limit is 80% used, tell the model once, with the numbers, so
        // it saves its work and reports instead of stopping mid-edit. Not stored.
        if (!limit_warned) {
            const double elapsed = std::chrono::duration<double>(std::chrono::steady_clock::now() - run_started).count();
            std::string near;
            if (max_seconds > 0 && elapsed >= 0.8 * max_seconds)
                near = std::to_string(static_cast<long long>(elapsed / 60)) + " of its " + minutes_text(max_seconds);
            else if (max_tokens > 0 && tokens >= max_tokens * 8 / 10)
                near = "about " + grouped_number(tokens) + " of its " + grouped_number(max_tokens) + " tokens";
            else if (max_run_cost > 0 && run_cost >= 0.8 * max_run_cost)
                near = usd(run_cost) + " of its " + usd(max_run_cost) + " cost limit";
            else if (max_requests > 0 && requests >= max_requests * 8 / 10)
                near = std::to_string(requests) + " of its " + grouped_number(max_requests) + " model requests";
            if (!near.empty()) {
                limit_warned = true;
                request_messages.push_back(
                    {{"role", "user"}, {"content", nebula::harness::with_harness_note(nebula::harness::run_limit_note(near), "")}});
            }
        }
        json request = {{"messages", request_messages}, {"tools", live_tools}};
        if (!live_system.empty())
            request["system"] = live_system;
        if (!session_name.empty())
            request["max_tokens"] = context_output_limit(session_name);

        if (usage_purpose == "chat" && !session_name.empty()) {
            const auto needed = estimate_request_tokens(request_messages, live_system, live_tools);
            const auto available = static_cast<size_t>(std::max(0, input_context_limit(session_name)));
            if (needed > available) {
                // When instructions and tool schemas alone do not fit, compaction cannot help:
                // the model's window is too small (common with a default Ollama num_ctx).
                const auto base = estimate_request_tokens(json::array(), live_system, live_tools);
                if (base > available)
                    return fail("context_budget",
                                "This model's context window is too small for Nubols: instructions and tools need about " +
                                    std::to_string(base) + " tokens, but only " + std::to_string(available) +
                                    " fit. Use a model with a larger window, raise Ollama's num_ctx or "
                                    "OLLAMA_CONTEXT_LENGTH, or set model_context_limits if the window is wrong.");
                return fail("context_budget", "Context exceeds the model input budget (about " + std::to_string(needed) + " of " +
                                                  std::to_string(available) +
                                                  " tokens). Compact the session with /compact or start a new chat.");
            }
        }
        if (!anthropic_replay.empty())
            request["anthropic_replay"] = anthropic_replay;
        Event pending_anthropic_replay{};
        nebula::debug::write("provider.request.started", {{"provider", provider},
                                                          {"session", session_name},
                                                          {"run_id", run_id},
                                                          {"attempt", provider_retry_attempt + 1},
                                                          {"message_count", request_messages.size()},
                                                          {"tool_count", live_tools.size()},
                                                          {"purpose", usage_purpose}});
        auto usage_identity = nebula::runtime::request_usage_identity(provider, request_model, url);
        if (turn.source_factory && turn.job_budget && !turn.job_budget->reserve_request())
            return fail("job_budget", "Batch job budget reached.");
        ++requests;
        // The request stops when the run is cancelled, or when the user steers
        // a message into this turn: the answer so far is kept and the next
        // request carries the message.
        RequestInterrupt interrupt(stop_flag, session_name);
        std::unique_ptr<EventSource> source = turn.source_factory ? turn.source_factory(provider, url, request, &interrupt.stop)
                                                                  : make_provider_source(provider, url, request, &interrupt.stop);

        if (!source)
            return deadline.expired.load() ? time_limit() : TurnResult{TurnStatus::Cancelled};

        std::string assistant_text;
        long long assistant_started_at_ms = 0;
        // Save the reply so far every few seconds while it streams, marked as
        // stopped, so a SIGKILL or power loss loses at most that interval. The
        // checkpoint after the stream replaces this draft with the real message.
        // The first text is saved at once; later text at most every interval.
        std::chrono::steady_clock::time_point last_draft{};
        size_t draft_bytes = 0;
        auto draft_checkpoint = [&](const std::string& text, long long started_at_ms) {
            if (!turn.checkpoint || text.size() == draft_bytes)
                return;
            const auto now = std::chrono::steady_clock::now();
            if (now - last_draft < kDraftCheckpointInterval)
                return;
            last_draft = now;
            draft_bytes = text.size();
            json draft = messages;
            draft.push_back({{"role", "assistant"},
                             {"content", text},
                             {"created_at_ms", started_at_ms},
                             {"completed_at_ms", message_timestamp_ms()},
                             {"stopped", true}});
            try {
                turn.checkpoint(draft);
            } catch (const std::exception& error) {
                nebula::debug::write("session.draft_checkpoint.failed", {{"session", session_name}, {"error", error.what()}});
            }
        };
        json latest_usage;
        json responses_reasoning = json::array();
        std::vector<PendingToolCall> tool_calls; // collected silently; executed after streaming
        bool end_agent = false;
        bool saw_error = false;
        bool saw_provider_output = false;
        bool provider_retryable = false;
        long long provider_retry_after_ms = 0;
        std::string provider_error;
        bool provider_needs_setup = false;

        RunRegistry::instance().set_status(run_id, "thinking");
        if (cbs.on_request_start)
            cbs.on_request_start();
        while (auto ev = source->next()) {
            switch (ev->type) {
            case EventType::Thinking:
                saw_provider_output = true;
                if (cbs.on_thinking && !hide_thinking)
                    cbs.on_thinking(ev->text);
                break;

            case EventType::Text:
                saw_provider_output = true;
                RunRegistry::instance().set_status(run_id, "writing");
                if (assistant_started_at_ms == 0)
                    assistant_started_at_ms = message_timestamp_ms();
                assistant_text += ev->text;
                // Text is streamed immediately as it arrives.
                if (cbs.on_text)
                    cbs.on_text(ev->text);
                draft_checkpoint(assistant_text, assistant_started_at_ms);
                break;

            case EventType::ToolCallStart:
                saw_provider_output = true;
                RunRegistry::instance().set_status(run_id, "thinking");
                if (cbs.on_tool_start)
                    cbs.on_tool_start(ev->tool_name);
                break;

            case EventType::ExternalToolCall:
                saw_provider_output = true;
                RunRegistry::instance().set_status(run_id, "running_tools");
                if (!assistant_text.empty()) {
                    messages.push_back(
                        {{"role", "assistant"},
                         {"content", std::move(assistant_text)},
                         {"created_at_ms", assistant_started_at_ms == 0 ? message_timestamp_ms() : assistant_started_at_ms},
                         {"completed_at_ms", message_timestamp_ms()}});
                    assistant_text.clear();
                    assistant_started_at_ms = 0;
                    draft_bytes = 0;
                }
                messages.push_back({{"role", "tool_use"},
                                    {"name", ev->tool_name},
                                    {"id", ev->tool_id},
                                    {"item_id", ev->tool_item_id},
                                    {"created_at_ms", message_timestamp_ms()},
                                    {"args", ev->tool_args}});
                checkpoint();
                if (cbs.on_tool_call_event)
                    cbs.on_tool_call_event({ev->tool_name, ev->tool_id, "", ev->tool_args, json::object()});
                else if (cbs.on_tool_call)
                    cbs.on_tool_call(ev->tool_name, ev->tool_args);
                break;

            case EventType::ExternalToolResult:
                saw_provider_output = true;
                messages.push_back({{"role", "tool_result"},
                                    {"name", ev->tool_name},
                                    {"id", ev->tool_id},
                                    {"item_id", ev->tool_item_id},
                                    {"created_at_ms", message_timestamp_ms()},
                                    {"result", ev->protocol_data}});
                checkpoint();
                if (cbs.on_tool_result_event)
                    cbs.on_tool_result_event({ev->tool_name, ev->tool_id, "", ev->tool_args, ev->protocol_data});
                else if (cbs.on_tool_result)
                    cbs.on_tool_result(ev->tool_name, ev->protocol_data);
                break;

            case EventType::ToolCall:
                saw_provider_output = true;
                RunRegistry::instance().set_status(run_id, "thinking");
                // Collected silently — not printed here. Execution happens
                // after the stream ends so text finishes rendering first.
                tool_calls.push_back({ev->tool_name, ev->tool_id, ev->tool_item_id, ev->tool_args});
                break;

            case EventType::Usage:
                latest_usage = ev->usage;
                break;

            case EventType::ResponsesReasoning:
                saw_provider_output = true;
                responses_reasoning.push_back(std::move(ev->protocol_data));
                break;

            case EventType::AnthropicAssistant:
                pending_anthropic_replay = std::move(*ev);
                break;

            case EventType::Done:
                break;

            case EventType::Error:
                saw_error = true;
                provider_error = ev->error;
                // Any provider that refuses the key or sign-in, too.
                provider_needs_setup = ev->needs_setup || ev->http_status == 401 || ev->error.rfind("HTTP 401", 0) == 0;
                // A quota exhausted for this account cannot recover within
                // the short transport retry window, even when HTTP is 429.
                provider_retryable = ev->error.find("usage_limit_reached") == std::string::npos &&
                                     ev->error.find("subscription_sharing_usage_limit_exceeded") == std::string::npos &&
                                     ev->error.find("insufficient_quota") == std::string::npos &&
                                     ev->error.find("billing_hard_limit_reached") == std::string::npos &&
                                     (ev->retryable || legacy_retryable_provider_error(ev->error));
                provider_retry_after_ms = std::max(provider_retry_after_ms, ev->retry_after_ms);
                break;

            case EventType::End:
                end_agent = true;
                break;
            }
        }

        const bool steer_cut = interrupt.finish() && !stop_flag->load();
        if (steer_cut) {
            // Calls from a cut answer are dropped: the model decides again
            // with the user's message.
            tool_calls.clear();
            saw_error = false;
            end_agent = false;
            pending_anthropic_replay = {};
            responses_reasoning = json::array();
        }

        // Presentation is handled by the caller.
        if (cbs.on_request_end)
            cbs.on_request_end(!tool_calls.empty(), assistant_text);

        const bool cancelled = stop_flag && stop_flag->load();
        if (end_agent && !cancelled)
            return {TurnStatus::Ended};

        // A 2xx response with no completion payload is not a successful turn.
        // Some OpenAI-compatible gateways close an overloaded stream this way.
        if (!saw_error && !saw_provider_output && !cancelled && !steer_cut) {
            saw_error = true;
            provider_retryable = true;
            provider_error = "Provider returned an empty completion";
        }

        // A provider transport failure after a tool result used to terminate
        // the turn even though the tool had completed successfully. Retry only
        // when nothing was streamed, making the request safe to repeat.
        constexpr int max_provider_retries = 3;
        const bool retry_provider =
            saw_error && !saw_provider_output && !cancelled && provider_retryable && provider_retry_attempt < max_provider_retries;

        json responses_state;
        if (!saw_error && !cancelled && !responses_reasoning.empty())
            responses_state = {{"provider", provider}, {"model", request_model}, {"items", std::move(responses_reasoning)}};
        const auto assistant_bytes = assistant_text.size();
        // A step's text is kept with its tool calls too ("Let me check the
        // config." before reading it): history, the model's next requests and
        // every reloaded view show what was said, not only what was run.
        if (!assistant_text.empty()) {
            json assistant = {{"role", "assistant"},
                              {"content", std::move(assistant_text)},
                              {"created_at_ms", assistant_started_at_ms == 0 ? message_timestamp_ms() : assistant_started_at_ms},
                              {"completed_at_ms", message_timestamp_ms()}};
            if (responses_state.is_object())
                assistant["responses_state"] = responses_state;
            if (cancelled)
                assistant["stopped"] = true;
            messages.push_back(std::move(assistant));
        } else if (cancelled) {
            messages.push_back({{"role", "assistant"},
                                {"content", ""},
                                {"created_at_ms", message_timestamp_ms()},
                                {"completed_at_ms", message_timestamp_ms()},
                                {"stopped", true}});
        }
        // After a refusal Claude Code continues on another model: count it as that one.
        if (latest_usage.is_object() && latest_usage.value("_nebula_claude_fallback", json{}).is_string())
            usage_identity["model"] = latest_usage["_nebula_claude_fallback"];
        // Claude Code hands over a response's tool calls one at a time, so one
        // model request can span several steps; the provider marks the later
        // ones. They add no request, usage record or status line.
        const bool same_request = latest_usage.is_object() && latest_usage.value("_nebula_same_request", false);
        if (same_request) {
            --requests;
            // Released where it was reserved: the runner for injected sources,
            // make_provider_source otherwise.
            if (turn.source_factory && turn.job_budget)
                turn.job_budget->release_request();
            else if (const auto* context = current_run_context(); context && context->job_budget)
                context->job_budget->release_request();
        } else if (latest_usage.is_object() && !latest_usage.empty()) {
            tokens += latest_usage.value("total_tokens",
                                         latest_usage.value("input_tokens", latest_usage.value("prompt_tokens", 0LL)) +
                                             latest_usage.value("output_tokens", latest_usage.value("completion_tokens", 0LL)));
        } else {
            tokens += static_cast<long long>(estimate_request_tokens(request_messages, live_system, live_tools)) +
                      static_cast<long long>((assistant_bytes + 3) / 4);
        }
        if (!same_request && latest_usage.is_object() && !latest_usage.empty()) {
            const auto price =
                nebula::runtime::request_usage_details(usage_identity, latest_usage).value("price_estimate", json::object());
            if (price.value("status", "") == "estimated_api_cost" && price.contains("amount") && price["amount"].is_number()) {
                run_cost += price["amount"].get<double>();
                run_cost_known = true;
            }
            const long long input = nebula::runtime::usage_input_tokens(latest_usage);
            if (input >= 0) {
                context_tokens = latest_usage.value("_nebula_context_tokens", input);
                run_input_tokens += input;
            }
            run_cached_tokens += cached_input_tokens(latest_usage);
            run_output_tokens +=
                std::max(usage_number(latest_usage, "output_tokens"), usage_number(latest_usage, "completion_tokens"));
        }
        if (!same_request && !session_name.empty() && latest_usage.is_object() && !latest_usage.empty()) {
            size_t usage_message_count =
                update_context_usage ? effective_messages_for_session(session_name, messages).size() : request_messages.size();
            record_llm_request(session_name, usage_purpose,
                               stop_flag->load() || steer_cut ? "cancelled"
                               : saw_error                    ? "error"
                                                              : "success",
                               latest_usage, update_context_usage, usage_message_count, provider_error, usage_identity);
        } else if (!same_request && !session_name.empty()) {
            std::string status = "missing_usage";
            if ((stop_flag && stop_flag->load()) || steer_cut)
                status = "cancelled";
            else if (saw_error)
                status = "error";
            record_llm_request(session_name, usage_purpose, status, json::object(), update_context_usage, request_messages.size(),
                               provider_error, usage_identity);
        }

        checkpoint();

        // The steered message is taken at the top of the loop.
        if (steer_cut)
            continue;

        if (retry_provider) {
            ++provider_retry_attempt;
            const long long exponential_ms = std::min<long long>(8000, 500LL << (provider_retry_attempt - 1));
            const long long delay_ms = std::min<long long>(30000, std::max(exponential_ms, provider_retry_after_ms));
            nebula::debug::write("provider.request.retry", {{"provider", provider},
                                                            {"session", session_name},
                                                            {"run_id", run_id},
                                                            {"attempt", provider_retry_attempt},
                                                            {"delay_ms", delay_ms},
                                                            {"error", provider_error}});
            RunRegistry::instance().set_status(run_id, "retrying");
            if (cbs.on_retry)
                cbs.on_retry(provider_retry_attempt + 1, max_provider_retries + 1, provider_error);
            if (!wait_for_retry(std::chrono::milliseconds(delay_ms), stop_flag)) {
                if (deadline.expired.load())
                    return time_limit();
                return {TurnStatus::Cancelled};
            }
            continue;
        }

        if (saw_error && !cancelled) {
            nebula::debug::write("provider.request.failed", {{"provider", provider},
                                                             {"session", session_name},
                                                             {"run_id", run_id},
                                                             {"attempts", provider_retry_attempt + 1},
                                                             {"partial_output", saw_provider_output},
                                                             {"error", provider_error}});
            return fail("provider_error", provider_error, provider_needs_setup ? provider : "");
        }

        if (deadline.expired.load())
            return time_limit();
        if (cancelled) {
            nebula::debug::write("provider.request.cancelled",
                                 {{"provider", provider}, {"session", session_name}, {"run_id", run_id}, {"error", provider_error}});
            return {TurnStatus::Cancelled};
        }
        if (tool_calls.empty()) {
            nebula::debug::write("provider.request.completed", {{"provider", provider},
                                                                {"session", session_name},
                                                                {"run_id", run_id},
                                                                {"attempts", provider_retry_attempt + 1},
                                                                {"output_bytes", assistant_bytes}});
            // The user steered while this answer streamed: keep the turn going.
            if (absorb_steering())
                continue;
            return {TurnStatus::Completed};
        }

        provider_retry_attempt = 0;
        if (!pending_anthropic_replay.tool_id.empty()) {
            const auto& blocks = pending_anthropic_replay.protocol_data;
            const bool signed_blocks = std::any_of(blocks.begin(), blocks.end(), [](const json& block) {
                const auto type = block.value("type", "");
                return type == "thinking" || type == "redacted_thinking";
            });
            if (signed_blocks || !signed_prefix.empty()) {
                signed_prefix = std::move(request_messages);
                signed_history_size = messages.size();
                signed_tools = live_tools;
                signed_system = live_system;
            }
            anthropic_replay[pending_anthropic_replay.tool_id] = std::move(pending_anthropic_replay.protocol_data);
        }

        if (responses_state.is_object() && !tool_calls.empty())
            tool_calls.front().responses_state = std::move(responses_state);
        for (auto& call : tool_calls) {
            if (deadline.expired.load())
                return time_limit();
            if (stop_flag->load())
                return {TurnStatus::Cancelled};
            auto tool_result = execute_tool_call(call, messages, cbs, session_name, run_id, stop_flag, run_context);
            checkpoint();
            if (deadline.expired.load())
                return time_limit();
            if (stop_flag->load())
                return {TurnStatus::Cancelled};
            if (max_repeated > 0 && !messages.empty() && messages.back().contains("result")) {
                auto& previous = repeated[call.name + "\n" + call.args.dump()];
                json comparable = messages.back()["result"];
                // Each shell execution gets a new log, even for identical output.
                if (comparable.is_object())
                    comparable.erase("log_path");
                const std::string value = comparable.dump();
                previous.second = previous.first == value ? previous.second + 1 : 1;
                previous.first = value;
                if (previous.second >= max_repeated)
                    return fail("no_progress", "Run paused: repeated tool call returned the same result: " + call.name);
                // Say so one call before the pause, so the model can change course
                // instead of being stopped without warning.
                if (previous.second >= 2 && previous.second == max_repeated - 1 && messages.back()["result"].is_object())
                    messages.back()["result"]["harness_note"] =
                        "This call returned the same result " + std::to_string(previous.second) +
                        " times in a row. One more identical result pauses the run as making no progress: try a "
                        "different call, or wait for the work in another way.";
            }
            if (tool_result.return_to_caller)
                return {TurnStatus::Completed};
        }
        // Like FreeHand's meter: after each step that ran tools, store one line
        // with the context size, the run's tokens, cost and time, and any limits,
        // so the model can pace its work. It is stored (a silent event the
        // transcript hides), so history stays append-only and the cache holds.
        if (!session_name.empty() && !tool_calls.empty() && !same_request) {
            const json window = context_window_status(session_name);
            const long long window_tokens = window.value("window", 0LL);
            std::vector<std::string> parts = {"step " + std::to_string(requests)};
            if (context_tokens >= 0) {
                std::string context = "context " + grouped_number(context_tokens) + " tokens";
                if (window_tokens > 0) {
                    context += " (" + std::to_string(context_tokens * 100 / window_tokens) + "% of " + grouped_number(window_tokens);
                    const long long threshold = window.value("auto_compact", 0LL);
                    if (use_compaction && window.value("auto_compact_enabled", false) && threshold > 0)
                        context += "; auto-compact in " + grouped_number(std::max(0LL, threshold - context_tokens));
                    context += ")";
                }
                parts.push_back(context);
            }
            if (run_input_tokens > 0 || run_output_tokens > 0) {
                std::string used = "this run " + grouped_number(run_input_tokens) + " in";
                if (run_cached_tokens > 0)
                    used += " (" + grouped_number(run_cached_tokens) + " cached)";
                used += ", " + grouped_number(run_output_tokens) + " out";
                if (max_tokens > 0)
                    used += " of a " + grouped_number(max_tokens) + "-token limit";
                parts.push_back(used);
            }
            if (run_cost_known)
                parts.push_back(usd(run_cost) + (max_run_cost > 0 ? " of " + usd(max_run_cost) : std::string()) + " estimated cost");
            const auto elapsed_seconds =
                std::chrono::duration_cast<std::chrono::seconds>(std::chrono::steady_clock::now() - run_started).count();
            parts.push_back(elapsed_text(elapsed_seconds) + (max_seconds > 0 ? " of " + minutes_text(max_seconds) : std::string()) +
                            " elapsed");
            if (max_requests > 0)
                parts.push_back(std::to_string(requests) + " of " + grouped_number(max_requests) + " model requests");
            std::string line;
            for (const auto& part : parts)
                line += (line.empty() ? "" : " | ") + part;
            messages.push_back({{"role", "event"},
                                {"event", "status"},
                                {"silent", true},
                                {"passive", true},
                                {"content", nebula::harness::status_line(line)},
                                {"created_at_ms", message_timestamp_ms()}});
            checkpoint();
        }
        // All results sent back in one request on the next loop iteration.
    }
}
