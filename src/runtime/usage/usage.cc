#include "runtime/usage/usage.hpp"
#include "config/config.hpp"
#include "platform/process.hpp"
#include "remote/added_providers.hpp"
#include "remote/model_registry.hpp"
#include "session/chat_registry.hpp"
#include "session/session.hpp"
#include <algorithm>
#include <cctype>
#include <chrono>
#include <cmath>
#include <ctime>
#include <filesystem>
#include <limits>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <stdexcept>
#include <unordered_map>
#include <vector>

namespace nebula::runtime {
namespace {
namespace fs = std::filesystem;

struct SyncedSessionUsage {
    fs::file_time_type mtime{};
    std::uintmax_t size = 0;
    std::string display_name;
    json legacy = json::object();
};

std::mutex g_sync_mutex;
std::string g_sync_dir;
std::unordered_map<std::string, SyncedSessionUsage> g_synced_sessions;

std::string legacy_event_id(const std::string& session, const json& event, size_t index) {
    return "legacy_" + session + "_" + std::to_string(index) + "_" + std::to_string(event.value("created_at", 0LL));
}
std::string date(long long timestamp) {
    time_t t = timestamp;
    tm local = nebula::platform::local_time(t);
    char result[16];
    std::strftime(result, sizeof(result), "%Y-%m-%d", &local);
    return result;
}
// The saved records, read in place: `list` points into `ledger` and `legacy`.
struct UsageRecords {
    UsageLedger ledger;
    json legacy = json::object();
    std::vector<const json*> list;
    std::map<std::string, std::string> titles; // Of the chats there are now
};
std::shared_ptr<const UsageRecords> usage_records(int days = 0, long long now = 0) {
    // Release session locks before acquiring the usage lock. Writers use the
    // opposite path (session -> statistics), so these locks must not nest here.
    const std::string dir = nebula_dir();
    const fs::path chats_dir = fs::path(dir) / "chats";
    std::vector<std::pair<std::string, json>> batch;
    auto result = std::make_shared<UsageRecords>();
    json& legacy = result->legacy;

    {
        std::lock_guard<std::mutex> lock(g_sync_mutex);
        if (g_sync_dir != dir) {
            g_sync_dir = dir;
            g_synced_sessions.clear();
        }
    }

    for (const auto& chat : chat_registry_snapshot()) {
        const std::string display = chat.display_name.empty() ? chat.name : chat.display_name;
        result->titles[chat.name] = display;
        std::error_code ec;
        const fs::path spath = chats_dir / (chat.name + ".session");
        const auto mtime = fs::last_write_time(spath, ec);
        const bool has_stat = !ec;
        const auto fsize = has_stat ? fs::file_size(spath, ec) : 0;
        const bool stat_ok = has_stat && !ec;

        if (stat_ok) {
            std::lock_guard<std::mutex> lock(g_sync_mutex);
            const auto it = g_synced_sessions.find(chat.name);
            if (it != g_synced_sessions.end() && it->second.mtime == mtime && it->second.size == fsize &&
                it->second.display_name == display) {
                if (!it->second.legacy.empty())
                    legacy.update(it->second.legacy);
                continue;
            }
        }

        const auto saved = load_session_usage(chat.name);
        const auto modern = saved.value("llm_request_log", json::array());
        const auto records = modern.empty() ? saved.value("usage_log", json::array()) : modern;
        json chat_legacy = json::object();
        if (records.is_array()) {
            size_t index = 0;
            for (auto event : records) {
                if (!event.is_object()) {
                    ++index;
                    continue;
                }
                if (!event.contains("event_id")) {
                    event["event_id"] = legacy_event_id(chat.name, event, index);
                    event["session_id"] = chat.name;
                    event["display_name"] = display;
                    chat_legacy[event["event_id"].get<std::string>()] = event;
                } else {
                    event["display_name"] = display;
                    batch.emplace_back(chat.name, std::move(event));
                }
                ++index;
            }
        }
        if (!chat_legacy.empty())
            legacy.update(chat_legacy);
        if (stat_ok) {
            std::lock_guard<std::mutex> lock(g_sync_mutex);
            if (g_sync_dir == dir)
                g_synced_sessions[chat.name] = SyncedSessionUsage{mtime, fsize, display, std::move(chat_legacy)};
        }
    }
    if (!batch.empty() && !record_usage_events_batch(batch))
        throw std::runtime_error("Cannot preserve local usage statistics");
    result->ledger = usage_ledger_snapshot(days, now);
    const auto cleared = result->ledger.cleared_at_ms;
    // By id, and a chat's own copy of a record wins over the ledger's.
    std::map<std::string_view, const json*> by_id;
    const auto add = [&](const json& records) {
        for (auto it = records.begin(); it != records.end(); ++it)
            by_id[it.key()] = &it.value();
    };
    for (const auto& day : result->ledger.days)
        add(*day);
    add(legacy);
    for (const auto& [id, value] : by_id)
        if (!cleared || value->value("created_at_ms", value->value("created_at", 0LL) * 1000) > cleared)
            result->list.push_back(value);
    return result;
}
} // namespace

// Loopback and *.localhost endpoints: Ollama, LM Studio, llama.cpp, vLLM and
// other servers running on this machine.
static bool local_endpoint(const std::string& endpoint) {
    const auto scheme = endpoint.find("://");
    if (scheme == std::string::npos)
        return false;
    auto host = endpoint.substr(scheme + 3);
    host = host.substr(0, host.find_first_of("/?#"));
    if (const auto at = host.rfind('@'); at != std::string::npos)
        host.erase(0, at + 1);
    if (!host.empty() && host.front() == '[')
        host = host.substr(1, host.find(']') - 1);
    else
        host = host.substr(0, host.find(':'));
    for (auto& ch : host)
        ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
    return host == "localhost" || host == "::1" || host.rfind("127.", 0) == 0 ||
           (host.size() > 10 && host.compare(host.size() - 10, 10, ".localhost") == 0);
}

// Catalog prices are list prices for a provider's own endpoint. A gateway or
// proxy in front of OpenAI or Anthropic may charge differently, so those use
// model_prices instead. Cloud providers bill through their own endpoints.
static bool catalog_priced_endpoint(const std::string& provider, const std::string& endpoint) {
    if (provider == "anthropic")
        return endpoint.rfind("https://api.anthropic.com/", 0) == 0;
    if (provider == "openai")
        return endpoint.rfind("https://api.openai.com/", 0) == 0;
    return provider == "claude-agent" || provider == "azure" || provider == "google-vertex" || provider == "amazon-bedrock";
}

json request_usage_identity(const std::string& provider, const std::string& model, const std::string& endpoint) {
    const auto now = static_cast<long long>(std::time(nullptr));
    const std::string prefix = provider + "/";
    const std::string bare = model.rfind(prefix, 0) == 0 ? model.substr(prefix.size()) : model;
    const auto config = load_config();
    const auto prices = config.value("model_prices", json::object());
    const std::string key = provider + "/" + bare;
    // An added provider has the list prices of the service it connects to.
    const auto added = find_added_provider(provider);
    const std::string service = added ? added->type : provider;
    json pricing = prices.is_object() ? prices.value(key, json::object()) : json::object();
    if (!pricing.is_object())
        pricing = json::object();
    // Models served from this machine (a custom provider at a loopback address,
    // such as Ollama or LM Studio) cost nothing unless model_prices says otherwise.
    // Built-in providers are never assumed free: a local proxy may front a paid API.
    static const std::set<std::string> built_in = {"anthropic",    "openai", "openai-chatgpt", "codex",          "opencode-go",
                                                   "claude-agent", "azure",  "google-vertex",  "amazon-bedrock", "openrouter"};
    const bool local = !built_in.count(service) && local_endpoint(endpoint);
    // A configured model_prices entry wins; otherwise use the models.dev catalog.
    if ((!prices.is_object() || !prices.contains(key)) && catalog_priced_endpoint(service, endpoint))
        pricing = registry_model_prices(service, bare);
    const bool subscription =
        provider == "codex" || provider == "openai-chatgpt" || provider == "opencode-go" || provider == "antigravity";
    const bool api = !subscription && (!pricing.empty() || service == "openai" || service == "anthropic");
    const bool free_local = !subscription && local && pricing.empty();
    return {{"model", model},
            {"provider", provider},
            {"started_at", now},
            {"billing_kind", subscription ? "subscription"
                             : free_local ? "local"
                             : api        ? "api"
                                          : "unknown"},
            {"pricing_snapshot", std::move(pricing)}};
}
// The object a record holds under `key`, or an empty one, without copying it.
const json& object_field(const json& record, const char* key) {
    static const json none = json::object();
    const auto found = record.find(key);
    return found != record.end() && found->is_object() ? *found : none;
}
// Whether a plan covered the request. Antigravity only runs on an account's plan,
// though its first requests were recorded without saying so.
bool plan_request(const json& record) {
    return record.value("billing_kind", "") == "subscription" || record.value("provider", "") == "antigravity" ||
           object_field(record, "price_estimate").value("status", "") == "subscription";
}
// What a plan request would have cost at the API list price of its model. Plans
// are not billed per token. Each model's price is looked up once.
class PlanPrices {
public:
    std::optional<double> estimate(const json& record, const std::string& provider, const json& tokens) {
        const std::string model = record.value("model", "");
        auto [entry, added] = prices_.try_emplace(provider + "/" + model);
        if (added) {
            const auto captured = record.value("pricing_snapshot", json::object());
            entry->second = captured.is_object() && !captured.empty() ? captured : registry_model_prices(provider, model);
        }
        return list_price_estimate(entry->second, tokens.value("input", 0LL), tokens.value("output", 0LL),
                                   tokens.value("cached", 0LL));
    }

private:
    std::map<std::string, json> prices_;
};

static json usage_snapshot_for_records(int days, long long now, const std::vector<const json*>& records) {
    if (!now)
        now = std::time(nullptr);
    // Build calendar days, rather than assuming local days are always 24 hours.
    time_t end = now;
    tm midnight = nebula::platform::local_time(end);
    midnight.tm_hour = midnight.tm_min = midnight.tm_sec = 0;
    midnight.tm_mday -= days - 1;
    midnight.tm_isdst = -1;
    const auto beginning = std::mktime(&midnight);
    std::map<std::string, json> daily;
    for (int i = 0; i < days; ++i) {
        tm day = midnight;
        day.tm_mday += i;
        day.tm_isdst = -1;
        daily[date(std::mktime(&day))] = {{"requests", 0LL},
                                          {"measured_requests", 0LL},
                                          {"tokens", 0LL},
                                          {"input", 0LL},
                                          {"output", 0LL},
                                          {"cached", 0LL},
                                          {"estimated_api_cost", 0.0},
                                          {"priced_requests", 0LL},
                                          {"unknown_pricing_requests", 0LL},
                                          {"reported_cost_requests", 0LL},
                                          {"catalog_cost_requests", 0LL},
                                          {"configured_cost_requests", 0LL},
                                          {"local_requests", 0LL},
                                          {"subscription_requests", 0LL},
                                          {"plan_api_cost", 0.0},
                                          {"plan_priced_requests", 0LL},
                                          {"missing_usage_requests", 0LL}};
    }
    std::map<std::string, json> subscriptions;
    PlanPrices plan_prices;
    long long legacy_requests = 0;
    for (const json* saved : records) {
        const json& record = *saved;
        if (!record.is_object())
            continue;
        const long long timestamp = record.value("started_at", record.value("created_at", 0LL));
        if (!timestamp) {
            ++legacy_requests;
            continue;
        }
        if (timestamp < beginning || timestamp > now)
            continue;
        const auto found = daily.find(date(timestamp));
        if (found == daily.end())
            continue;
        auto& day = found->second;
        auto add = [&](const char* key, long long value = 1) {
            day[key] = day[key].get<long long>() + value;
        };
        add("requests");
        json detailed;
        if (!record.contains("tokens"))
            detailed = request_usage_details(record, record.value("usage", json::object()));
        const json& details = detailed.is_null() ? record : detailed;
        const auto& measured = object_field(details, "tokens");
        if (measured.value("measured", false)) {
            add("measured_requests");
            for (const char* key : {"input", "output", "cached"})
                add(key, measured.value(key, 0LL));
            add("tokens", measured.value("total", 0LL));
        } else
            add("missing_usage_requests");
        const auto& estimate = object_field(record, "price_estimate");
        const auto status = estimate.value("status", "unknown_pricing");
        if (plan_request(record)) {
            add("subscription_requests");
            auto provider = record.value("provider", "");
            if (provider.empty())
                provider = "unknown";
            auto& plan = subscriptions[provider];
            if (plan.is_null())
                plan = {{"provider", provider},    {"requests", 0LL},      {"measuredRequests", 0LL}, {"missingUsageRequests", 0LL},
                        {"inputTokens", 0LL},      {"outputTokens", 0LL},  {"cachedTokens", 0LL},     {"totalTokens", 0LL},
                        {"estimatedApiCost", 0.0}, {"pricedRequests", 0LL}};
            auto increment = [&](const char* key, long long value = 1) {
                plan[key] = plan[key].get<long long>() + value;
            };
            increment("requests");
            if (measured.value("measured", false)) {
                increment("measuredRequests");
                increment("inputTokens", measured.value("input", 0LL));
                increment("outputTokens", measured.value("output", 0LL));
                increment("cachedTokens", measured.value("cached", 0LL));
                increment("totalTokens", measured.value("total", 0LL));
                if (const auto amount = plan_prices.estimate(record, provider, measured)) {
                    add("plan_priced_requests");
                    day["plan_api_cost"] = day["plan_api_cost"].get<double>() + *amount;
                    increment("pricedRequests");
                    plan["estimatedApiCost"] = plan["estimatedApiCost"].get<double>() + *amount;
                }
            } else {
                increment("missingUsageRequests");
            }
        } else if (status == "estimated_api_cost" && estimate.contains("amount") && estimate["amount"].is_number()) {
            add("priced_requests");
            day["estimated_api_cost"] = day["estimated_api_cost"].get<double>() + estimate["amount"].get<double>();
            // Records written before cost_source existed were configured or built-in rates.
            const auto source = estimate.value("cost_source", "configured");
            add(source == "reported"  ? "reported_cost_requests"
                : source == "catalog" ? "catalog_cost_requests"
                : source == "local"   ? "local_requests"
                                      : "configured_cost_requests");
        } else
            add("unknown_pricing_requests");
    }
    json result = {{"days", days},      {"daily", json::array()},  {"undated_legacy_requests", legacy_requests},
                   {"currency", "USD"}, {"scope", "all_sessions"}, {"timezone", "local"}};
    for (const auto& item : daily) {
        auto day = item.second;
        day["date"] = item.first;
        result["daily"].push_back(std::move(day));
    }
    result["subscriptions"] = json::array();
    for (auto& [provider, totals] : subscriptions)
        result["subscriptions"].push_back(std::move(totals));
    return result;
}

json usage_snapshot(int days, long long now) {
    if (days < 1 || days > 3650)
        throw std::invalid_argument("Usage period must be 1 to 3650 days");
    return usage_snapshot_for_records(days, now, usage_records(days, now)->list);
}

double usage_cost_today() {
    const auto snapshot = usage_snapshot(1);
    double total = 0;
    for (const auto& day : snapshot.value("daily", json::array()))
        if (day.contains("estimated_api_cost") && day["estimated_api_cost"].is_number())
            total += day["estimated_api_cost"].get<double>();
    return total;
}

json usage_dashboard_snapshot(int days, long long now) {
    if (!now)
        now = std::time(nullptr);
    if (days < 1 || days > 3650)
        throw std::invalid_argument("Usage period must be 1 to 3650 days");
    const auto records = usage_records(days, now);
    const auto daily = usage_snapshot_for_records(days, now, records->list);
    const auto empty_totals = [] {
        return json{{"modelTurns", 0LL},      {"inputTokens", 0LL}, {"outputTokens", 0LL},          {"cachedTokens", 0LL},
                    {"reasoningTokens", 0LL}, {"totalTokens", 0LL}, {"estimatedCostMicrousd", 0LL}, {"cacheSavingsMicrousd", 0LL},
                    {"planCostMicrousd", 0LL}};
    };
    PlanPrices plan_prices;
    const auto accumulate = [](json& total, const json& event, long long plan_cost) {
        total["planCostMicrousd"] = total["planCostMicrousd"].get<long long>() + plan_cost;
        total["modelTurns"] = total["modelTurns"].get<long long>() + 1;
        const auto& tokens = object_field(event, "tokens");
        if (tokens.value("measured", false)) {
            for (const auto& key : std::vector<std::pair<const char*, const char*>>{{"inputTokens", "input"},
                                                                                    {"outputTokens", "output"},
                                                                                    {"cachedTokens", "cached"},
                                                                                    {"reasoningTokens", "reasoning"},
                                                                                    {"totalTokens", "total"}})
                total[key.first] = total[key.first].get<long long>() + tokens.value(key.second, 0LL);
        }
        const auto& price = object_field(event, "price_estimate");
        if (price.value("status", "") == "estimated_api_cost" && price.contains("amount") && price["amount"].is_number()) {
            const double amount = price["amount"].get<double>() * 1000000.0;
            if (std::isfinite(amount) && amount >= 0 && amount < static_cast<double>(std::numeric_limits<long long>::max()))
                total["estimatedCostMicrousd"] = total["estimatedCostMicrousd"].get<long long>() + std::llround(amount);
        }
    };
    std::map<std::string, json> timeline, models, sessions, model_timeline;
    for (const auto& day : daily["daily"]) {
        auto total = empty_totals();
        total["date"] = day["date"];
        timeline[day["date"].get<std::string>()] = std::move(total);
    }
    json totals = empty_totals();
    json completeness = {{"measuredRequests", 0LL},       {"missingUsageRequests", 0LL}, {"subscriptionRequests", 0LL},
                         {"unknownPricingRequests", 0LL}, {"reportedCostRequests", 0LL}, {"estimatedCostRequests", 0LL},
                         {"localRequests", 0LL}};
    for (const json* saved : records->list) {
        const auto timestamp = saved->value("started_at", saved->value("created_at", 0LL));
        const auto day = date(timestamp);
        if (!timestamp || timestamp > now || !timeline.count(day))
            continue;
        json detailed;
        if (!saved->contains("tokens")) {
            detailed = *saved;
            detailed.update(request_usage_details(*saved, saved->value("usage", json::object())));
        }
        const json& event = detailed.is_null() ? *saved : detailed;
        const std::string provider = event.value("provider", "").empty() ? "unknown" : event.value("provider", "");
        const std::string model = event.value("model", "").empty() ? "unknown" : event.value("model", "");
        const std::string model_key = provider + "\n" + model;
        const std::string session = event.value("session_id", "unknown");
        if (!models.count(model_key)) {
            models[model_key] = empty_totals();
            models[model_key].update({{"provider", provider}, {"model", model}});
        }
        if (!sessions.count(session)) {
            sessions[session] = empty_totals();
            const auto current = records->titles.find(session);
            const std::string title = current != records->titles.end() ? current->second : event.value("display_name", session);
            sessions[session].update({{"sessionId", session}, {"displayName", title}, {"lastOccurredAt", 0LL}});
        }
        const std::string daily_key = day + "\n" + model_key;
        if (!model_timeline.count(daily_key)) {
            model_timeline[daily_key] = empty_totals();
            model_timeline[daily_key].update({{"date", day}, {"provider", provider}, {"model", model}});
        }
        const auto price = object_field(event, "price_estimate").value("status", "unknown_pricing");
        const bool subscription = plan_request(event);
        const bool measured = event["tokens"].value("measured", false);
        long long plan_cost = 0;
        if (subscription && measured)
            if (const auto amount = plan_prices.estimate(event, provider, event["tokens"]))
                plan_cost = std::llround(*amount * 1000000.0);
        for (json* target : {&totals, &timeline[day], &models[model_key], &sessions[session], &model_timeline[daily_key]})
            accumulate(*target, event, plan_cost);
        sessions[session]["lastOccurredAt"] = std::max(sessions[session]["lastOccurredAt"].get<long long>(), timestamp * 1000);
        const char* coverage = measured ? "measuredRequests" : "missingUsageRequests";
        completeness[coverage] = completeness[coverage].get<long long>() + 1;
        if (subscription)
            completeness["subscriptionRequests"] = completeness["subscriptionRequests"].get<long long>() + 1;
        else if (price != "estimated_api_cost")
            completeness["unknownPricingRequests"] = completeness["unknownPricingRequests"].get<long long>() + 1;
        else {
            // Where the amount came from: the provider's own figure, a local model, or an estimate.
            const auto source = object_field(event, "price_estimate").value("cost_source", "configured");
            const char* key = source == "reported" ? "reportedCostRequests"
                              : source == "local"  ? "localRequests"
                                                   : "estimatedCostRequests";
            completeness[key] = completeness[key].get<long long>() + 1;
        }
    }
    const auto values = [](const auto& collection) {
        json result = json::array();
        for (const auto& item : collection)
            result.push_back(item.second);
        return result;
    };
    char zone[64];
    const time_t time = now;
    tm local = nebula::platform::local_time(time);
    std::strftime(zone, sizeof(zone), "%Z", &local);
    return {{"scope", "local"},
            {"rangeDays", days},
            {"timezone", zone},
            {"currency", "USD"},
            {"totals", totals},
            {"sessions", values(sessions)},
            {"models", values(models)},
            {"timeline", values(timeline)},
            {"modelTimeline", values(model_timeline)},
            {"completeness", completeness},
            {"subscriptions", daily["subscriptions"]},
            {"retention", "Statistics survive chat deletion. Clear statistics removes recorded totals without deleting chats."}};
}
} // namespace nebula::runtime
