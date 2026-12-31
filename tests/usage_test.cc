#include "agent/context.hpp"
#include "remote/model_registry.hpp"
#include "runtime/configuration/commands.hpp"
#include "runtime/paths.hpp"
#include "runtime/usage/usage.hpp"
#include "session/session.hpp"
#include <cassert>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <thread>
using json = nebula::Json;
int main() {
    {
        // Anthropic-style usage reports cached input beside input_tokens.
        using nebula::runtime::usage_cached_tokens;
        using nebula::runtime::usage_input_tokens;
        const json claude = {
            {"input_tokens", 2}, {"cache_creation_input_tokens", 861}, {"cache_read_input_tokens", 40}, {"output_tokens", 4}};
        assert(usage_input_tokens(claude) == 903 && usage_cached_tokens(claude) == 40);
        const json openai = {{"prompt_tokens", 900}, {"completion_tokens", 4}, {"prompt_tokens_details", {{"cached_tokens", 40}}}};
        assert(usage_input_tokens(openai) == 900 && usage_cached_tokens(openai) == 40);
        assert(usage_input_tokens(json::object()) == -1);
    }
    char temporary[] = "/tmp/nubols-usage-XXXXXX";
    const auto home = mkdtemp(temporary);
    assert(home);
    setenv("HOME", home, 1);
    nebula::runtime::configure_paths({home, std::string(home) + "/state"});
    std::filesystem::create_directories(std::string(home) + "/state");
    json config = {
        {"model_prices",
         {{"local/model-a",
           {{"input_per_million", 1.0}, {"output_per_million", 3.0}, {"cached_input_per_million", 0.25}, {"source", "test"}}}}}};
    auto write_config = [&] {
        std::ofstream(std::string(home) + "/state/config.json") << config.dump();
    };
    write_config();
    const auto captured = nebula::runtime::request_usage_identity("local", "local/model-a");
    config["model_prices"]["local/model-a"]["input_per_million"] = 99;
    write_config();
    const json usage = {{"input_tokens", 1000},
                        {"output_tokens", 200},
                        {"input_tokens_details", {{"cached_tokens", 400}}},
                        {"output_tokens_details", {{"reasoning_tokens", 150}}}};
    auto details = nebula::runtime::request_usage_details(captured, usage);
    assert(details["model"] == "local/model-a" && details["provider"] == "local");
    assert(details["tokens"]["total"] == 1200 && details["tokens"]["cached"] == 400);
    assert(std::abs(details["price_estimate"]["amount"].get<double>() - .0013) < 1e-12);
    assert(details["pricing_snapshot"]["input_per_million"] == 1);
    auto subscription = nebula::runtime::request_usage_details(nebula::runtime::request_usage_identity("codex", "model-a"), usage);
    assert(subscription["price_estimate"]["status"] == "subscription" && subscription["price_estimate"]["amount"].is_null());
    assert(nebula::runtime::request_usage_details(nebula::runtime::request_usage_identity("opencode-go", "model-a"),
                                                  usage)["price_estimate"]["status"] == "subscription");
    auto missing_rates = captured;
    missing_rates["pricing_snapshot"].erase("cached_input_per_million");
    assert(nebula::runtime::request_usage_details(missing_rates, usage)["price_estimate"]["amount"].is_null());
    auto invalid = captured;
    invalid["pricing_snapshot"]["currency"] = 42;
    assert(nebula::runtime::request_usage_details(invalid, usage)["price_estimate"]["amount"].is_null());
    auto unknown_usage = nebula::runtime::request_usage_details(captured, json::object());
    assert(!unknown_usage["tokens"]["measured"].get<bool>() && unknown_usage["price_estimate"]["amount"].is_null());
    auto anthropic = nebula::runtime::request_usage_details(
        captured,
        {{"input_tokens", 1000}, {"output_tokens", 200}, {"cache_read_input_tokens", 400}, {"cache_creation_input_tokens", 100}});
    assert(anthropic["tokens"]["input"] == 1500 && anthropic["tokens"]["total"] == 1700);
    assert(anthropic["price_estimate"]["amount"].is_null());
    assert(nebula::runtime::request_usage_details(captured, {{"total_tokens", 1200}})["price_estimate"]["amount"].is_null());
    const auto haiku =
        nebula::runtime::request_usage_identity("anthropic", "claude-haiku-5-5", "https://api.anthropic.com/v1/messages");
    json haiku_usage = {{"input_tokens", 89000},
                        {"output_tokens", 5000},
                        {"cache_read_input_tokens", 10000},
                        {"cache_creation_input_tokens", 1000},
                        {"cache_creation", {{"ephemeral_5m_input_tokens", 500}, {"ephemeral_1h_input_tokens", 500}}}};
    const auto standard = nebula::runtime::request_usage_details(haiku, haiku_usage);
    assert(standard["tokens"]["input"] == 100000);
    assert(std::abs(standard["price_estimate"]["amount"].get<double>() - .0116625) < 1e-12);
    haiku_usage["input_tokens"] = 89001;
    const auto premium = nebula::runtime::request_usage_details(haiku, haiku_usage);
    assert(premium["price_estimate"]["context_tier_above_input_tokens"] == 100000);
    assert(std::abs(premium["price_estimate"]["amount"].get<double>() - .058313) < 1e-12);
    haiku_usage.erase("cache_creation");
    assert(nebula::runtime::request_usage_details(haiku, haiku_usage)["price_estimate"]["amount"].is_null());
    assert(haiku["pricing_snapshot"].value("source", "").rfind("models.dev bundled ", 0) == 0);
    {
        // Catalog prices: Anthropic's one-hour cache writes cost twice the input rate.
        const auto opus =
            nebula::runtime::request_usage_identity("anthropic", "claude-opus-5-5", "https://api.anthropic.com/v1/messages");
        assert(opus["pricing_snapshot"]["input_per_million"] == 4 && opus["pricing_snapshot"]["cache_write_1h_per_million"] == 8);
        // Cloud providers are priced from their own catalog entries.
        const auto azure = nebula::runtime::request_usage_identity("azure", "gpt-5.2", "https://example.openai.azure.com/");
        assert(azure["billing_kind"] == "api" && azure["pricing_snapshot"].value("input_per_million", 0.0) > 0);
        const auto bedrock = nebula::runtime::request_usage_identity("amazon-bedrock", "missing-model");
        assert(bedrock["billing_kind"] == "unknown" && bedrock["pricing_snapshot"].empty());
        // A gateway in front of Anthropic may charge differently: no list price.
        const auto proxied =
            nebula::runtime::request_usage_identity("anthropic", "claude-opus-5-5", "https://gateway.example/v1/messages");
        assert(proxied["pricing_snapshot"].empty());
        const auto priced = nebula::runtime::request_usage_details(opus, {{"input_tokens", 1000000}, {"output_tokens", 1000000}});
        assert(std::abs(priced["price_estimate"]["amount"].get<double>() - 24.0) < 1e-9);
        assert(priced["price_estimate"]["cost_source"] == "catalog");
        // A cost the provider reported wins over the catalog estimate.
        const auto reported =
            nebula::runtime::request_usage_details(opus, {{"input_tokens", 1000000}, {"output_tokens", 1000000}, {"cost", 0.25}});
        assert(reported["price_estimate"]["amount"] == 0.25 && reported["price_estimate"]["cost_source"] == "reported");
        // ... but never on a subscription, where the figure is notional.
        auto plan = opus;
        plan["billing_kind"] = "subscription";
        assert(nebula::runtime::request_usage_details(
                   plan, {{"input_tokens", 1}, {"output_tokens", 1}, {"cost", 0.25}})["price_estimate"]["status"] == "subscription");
        // Models served from this machine are free unless model_prices says otherwise.
        for (const auto* url : {"http://localhost:11434/v1/chat/completions", "http://127.0.0.1:1234/v1", "http://[::1]:8000/v1",
                                "http://ollama.localhost/v1"}) {
            const auto local = nebula::runtime::request_usage_identity("ollama", "llama", url);
            assert(local["billing_kind"] == "local");
            const auto free = nebula::runtime::request_usage_details(local, {{"input_tokens", 10}, {"output_tokens", 10}});
            assert(free["price_estimate"]["amount"] == 0.0 && free["price_estimate"]["cost_source"] == "local");
        }
        assert(nebula::runtime::request_usage_identity("ollama", "llama", "https://localhost.example.com/v1")["billing_kind"] ==
               "unknown");
        // A built-in provider behind a local proxy may still be a paid API.
        assert(nebula::runtime::request_usage_identity("openai", "gpt-5.2", "http://localhost:4000/v1")["billing_kind"] == "api");
        assert(nebula::runtime::request_usage_identity("claude-agent", "claude-haiku-5-5",
                                                       "http://localhost:8000/agent")["billing_kind"] != "local");
    }

    save_chat("ledger", json::array());
    record_llm_request("ledger", "chat", "success", usage, true, 1, "", captured);
    record_llm_request("ledger", "chat", "cancelled", json::object(), false, 1, "", captured);
    record_llm_request("ledger", "title", "success", usage, false, 1, "", subscription);
    record_llm_request("ledger", "chat", "success", usage, true, 1); // legacy/unknown identity
    const auto log = session_request_log("ledger");
    assert(log.size() == 4 && log[0]["pricing_snapshot"]["input_per_million"] == 1);
    assert(nebula::runtime::request_usage_details(captured, usage)["price_estimate"]["cost_source"] == "configured");
    const auto summary = nebula::runtime::usage_snapshot(7, std::time(nullptr) + 1);
    const auto today = summary["daily"].back();
    assert(summary["daily"].size() == 7 && today["requests"] == 4 && today["measured_requests"] == 3);
    assert(today["tokens"] == 3600 && today["cached"] == 1200 && today["missing_usage_requests"] == 1);
    assert(today["priced_requests"] == 1 && today["subscription_requests"] == 1 && today["unknown_pricing_requests"] == 2);
    assert(std::abs(today["estimated_api_cost"].get<double>() - .0013) < 1e-12);
    assert(today["configured_cost_requests"] == 1 && today["reported_cost_requests"] == 0 && today["local_requests"] == 0);
    const json plans = json::array({{{"provider", "codex"},
                                     {"requests", 1},
                                     {"measuredRequests", 1},
                                     {"missingUsageRequests", 0},
                                     {"inputTokens", 1000},
                                     {"outputTokens", 200},
                                     {"cachedTokens", 400},
                                     {"totalTokens", 1200},
                                     {"estimatedApiCost", 0.0},
                                     {"pricedRequests", 0}}});
    assert(summary["subscriptions"] == plans);
    // A plan model with no known list price is counted but not priced.
    assert(today["plan_priced_requests"] == 0 && today["plan_api_cost"] == 0.0);
    {
        // List prices: cached input at its own rate, falling back to the input rate.
        const json rates = {{"input_per_million", 2.0}, {"output_per_million", 10.0}, {"cached_input_per_million", 0.5}};
        assert(std::abs(*nebula::runtime::list_price_estimate(rates, 1000, 200, 400) - .0034) < 1e-12);
        assert(std::abs(
                   *nebula::runtime::list_price_estimate({{"input_per_million", 2.0}, {"output_per_million", 10.0}}, 1000, 200, 400) -
                   .004) < 1e-12);
        assert(!nebula::runtime::list_price_estimate(json::object(), 1, 1, 0));
        assert(!nebula::runtime::list_price_estimate({{"input_per_million", 1.0}, {"output_per_million", 1.0}, {"currency", "EUR"}}, 1,
                                                     1, 0));
    }
    // Verbose provider attribution must never enter persisted usage storage.
    json verbose = usage;
    verbose["attribution"] = {{"items", json::array({std::string(65536, 'x')})}};
    record_llm_request("ledger", "chat", "success", verbose, true, 1, "", captured);
    const auto path = std::string(home) + "/state/chats/ledger.session";
    json compact;
    {
        std::ifstream file(path);
        compact = json::parse(file);
    }
    assert(!compact.contains("usage_log"));
    // The chat keeps totals; each request is in its day's file.
    assert(!compact.contains("llm_request_log") && compact["request_totals"]["ledger"]["requests"] == 5);
    assert(compact["usage_days"].size() == 1);
    const auto recorded = session_request_log("ledger");
    assert(recorded.size() == 5 && !recorded.back()["usage"].contains("attribution"));
    assert(!compact["context_usage"]["usage"].contains("attribution"));
    assert(recorded.back()["price_estimate"] == log[0]["price_estimate"]);
    assert(recorded.back()["usage"]["cached_tokens"] == 400);
    assert(recorded.back()["usage"]["reasoning_tokens"] == 150);
    assert(compact["cumulative_usage"]["requests"] == 4);
    assert(context_snapshot("ledger", json::array())["usage_breakdown"]["chat"]["requests"] == 3);
    assert(std::filesystem::file_size(path) < 2500);
    json messages = json::array();
    for (const auto& line : {"/usage", "/usage 30d", "/usage 90d", "/usage 365d costs", "/usage costs 30d"}) {
        assert(nebula::runtime::is_command_line(line));
        const auto command = nebula::runtime::dispatch_session_command("", line, messages);
        assert(!command.run_agent && command.output.size() == 1 && command.output[0].kind == "usage");
        assert(command.data["daily"].size() == command.data["days"].get<size_t>());
        assert(command.data["costs"] == (std::string(line).find("costs") != std::string::npos));
    }
    for (const auto& line : {"/usage 0d", "/usage 3651d", "/usage -7d", "/usage 7d 30d", "/usage costs costs", "/usage 999999999999d",
                             "/usage garbage"}) {
        const auto command = nebula::runtime::dispatch_session_command("", line, messages);
        assert(!command.run_agent && command.output[0].kind == "text");
        assert(command.output[0].label.find("Usage: /usage") == 0);
    }
    assert(rename_chat("ledger", "ledger-renamed"));
    const auto dashboard = nebula::runtime::usage_dashboard_snapshot(30, std::time(nullptr) + 1);
    assert(dashboard["totals"]["modelTurns"] == 5);
    assert(dashboard["totals"]["totalTokens"] == 4800);
    assert(dashboard["totals"]["estimatedCostMicrousd"] == 2600);
    assert(dashboard["completeness"]["subscriptionRequests"] == 1);
    assert(dashboard["subscriptions"] == plans);
    assert(dashboard["completeness"]["missingUsageRequests"] == 1);
    assert(dashboard["models"].size() == 3);
    assert(dashboard["sessions"].size() == 1 && dashboard["sessions"][0]["sessionId"] == "ledger-renamed");
    assert(delete_chat("ledger-renamed"));
    const auto retained = nebula::runtime::usage_dashboard_snapshot(30, std::time(nullptr) + 1);
    assert(retained["totals"] == dashboard["totals"]);
    assert(retained["subscriptions"] == plans);
    const auto statistics = std::filesystem::path(home) / "state/usage";
    for (const auto& file : std::filesystem::directory_iterator(statistics)) {
        if (file.path().extension() != ".json")
            continue;
        const json records = json::parse(std::ifstream(file.path()));
        for (const auto& entry : records.items()) {
            assert(!entry.value().contains("usage") && !entry.value().contains("error"));
        }
    }
    nebula::runtime::clear_usage_statistics();
    const auto cleared = nebula::runtime::usage_dashboard_snapshot(30);
    assert(cleared["totals"]["modelTurns"] == 0 && cleared["subscriptions"].empty());
    {
        save_chat("plan-pricing", json::array());
        // A ChatGPT-plan (Codex) request is shown at the API price of the same model.
        record_llm_request("plan-pricing", "chat", "success", usage, true, 1, "",
                           nebula::runtime::request_usage_identity("codex", "gpt-5.2"));
        const auto priced = nebula::runtime::usage_snapshot(7, std::time(nullptr) + 1);
        const auto day = priced["daily"].back();
        const auto expected = nebula::runtime::list_price_estimate(registry_model_prices("codex", "gpt-5.2"), 1000, 200, 400);
        assert(expected && *expected > 0 && day["plan_priced_requests"] == 1 && day["subscription_requests"] == 1);
        assert(std::abs(day["plan_api_cost"].get<double>() - *expected) < 1e-12);
        assert(day["estimated_api_cost"] == 0.0 && day["priced_requests"] == 0); // plan cost stays out of API cost
        assert(priced["subscriptions"][0]["pricedRequests"] == 1);
        // The dashboard shows the same plan value as /usage, by model and by session.
        const auto page = nebula::runtime::usage_dashboard_snapshot(7, std::time(nullptr) + 1);
        const auto micros = std::llround(*expected * 1000000.0);
        assert(page["totals"]["planCostMicrousd"] == micros && page["totals"]["estimatedCostMicrousd"] == 0);
        assert(page["models"][0]["planCostMicrousd"] == micros && page["sessions"][0]["planCostMicrousd"] == micros);
        assert(delete_chat("plan-pricing"));
        nebula::runtime::clear_usage_statistics();
    }
    save_chat("after-clear", json::array());
    std::this_thread::sleep_for(std::chrono::milliseconds(2));
    record_llm_request("after-clear", "hook", "success", usage, false, 1, "", captured);
    assert(nebula::runtime::usage_dashboard_snapshot(30, std::time(nullptr) + 1)["totals"]["modelTurns"] == 1);
    record_llm_request("after-clear", "chat", "error", json::object(), false, 1, "",
                       nebula::runtime::request_usage_identity("opencode-go", "model-b"));
    record_llm_request("after-clear", "chat", "success", usage, false, 1, "", subscription);
    const auto mixed = nebula::runtime::usage_dashboard_snapshot(7, std::time(nullptr) + 1);
    assert(mixed["completeness"]["subscriptionRequests"] == 2 && mixed["subscriptions"].size() == 2);
    assert(mixed["subscriptions"][0] == plans[0]);
    const auto incomplete_plan = mixed["subscriptions"].at(1);
    assert(incomplete_plan["provider"] == "opencode-go" && incomplete_plan["requests"] == 1 &&
           incomplete_plan["missingUsageRequests"] == 1 && incomplete_plan["measuredRequests"] == 0 &&
           incomplete_plan["totalTokens"] == 0);
    bool rejected = false;
    try {
        nebula::runtime::usage_snapshot(0);
    } catch (...) {
        rejected = true;
    }
    assert(rejected);
    {
        // Records an older version left in the chat move out with the next
        // request, and stay while their file cannot be written.
        const auto recorded = session_request_log("after-clear");
        assert(recorded.size() == 3);
        const auto day = std::filesystem::path(home) / "state/usage" /
                         (load_session_usage("after-clear")["usage_days"][0].get<std::string>() + ".json");
        const auto read = [&](const std::string& file) {
            std::ifstream input(file);
            return json::parse(input);
        };
        json old = {{"llm_request_log", json::array()}};
        for (json entry : recorded) {
            entry["event_id"] = "old-" + entry["event_id"].get<std::string>();
            old["llm_request_log"].push_back(entry);
        }
        save_chat("older", json::array());
        std::ofstream(std::string(home) + "/state/chats/older.session") << old.dump();
        std::filesystem::rename(day, day.string() + ".aside");
        std::filesystem::create_directory(day);
        record_llm_request("older", "chat", "success", usage, true, 1, "", captured);
        json saved = read(std::string(home) + "/state/chats/older.session");
        assert(saved["llm_request_log"].size() == 4 && session_request_log("older").size() == 4);
        assert(context_snapshot("older", json::array())["ledger"]["requests"] == 4);
        std::filesystem::remove(day);
        std::filesystem::rename(day.string() + ".aside", day);
        record_llm_request("older", "chat", "success", usage, true, 1, "", captured);
        saved = read(std::string(home) + "/state/chats/older.session");
        assert(!saved.contains("llm_request_log") && session_request_log("older").size() == 5);
        assert(context_snapshot("older", json::array())["ledger"]["requests"] == 5);
        assert(rename_chat("older", "newer") && session_request_log("newer").size() == 5 && session_request_log("older").empty());
    }
    std::filesystem::remove_all(home);
    std::cout << "PASS: immutable usage identity/rates, cache pricing, subscription exclusion, unknown pricing and daily ledger "
                 "aggregation\n";
}
