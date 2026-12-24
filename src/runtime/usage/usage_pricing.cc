#include "runtime/usage/usage.hpp"
#include <algorithm>
#include <cmath>
using json = nebula::Json;
namespace nebula::runtime {
namespace {
long long tokens(const json& usage, std::initializer_list<const char*> names) {
    for (const char* key : names)
        if (usage.contains(key) && usage[key].is_number_integer())
            return std::max(0LL, usage[key].get<long long>());
    return 0;
}
bool token_field(const json& usage, std::initializer_list<const char*> names) {
    for (const char* key : names)
        if (usage.contains(key))
            return usage[key].is_number_integer() && usage[key].get<long long>() >= 0;
    return false;
}
bool rate(const json& prices, const char* key) {
    return prices.contains(key) && prices[key].is_number() && std::isfinite(prices[key].get<double>()) &&
           prices[key].get<double>() >= 0;
}
bool anthropic_cache_fields(const json& usage) {
    return usage.contains("cache_read_input_tokens") || usage.contains("cache_creation_input_tokens") ||
           (usage.contains("cache_creation") && usage["cache_creation"].is_object());
}
long long cache_write_tokens(const json& usage) {
    if (usage.contains("cache_creation_input_tokens"))
        return tokens(usage, {"cache_creation_input_tokens"});
    const auto creation = usage.value("cache_creation", json::object());
    return tokens(creation, {"ephemeral_5m_input_tokens"}) + tokens(creation, {"ephemeral_1h_input_tokens"});
}
} // namespace

std::optional<double> list_price_estimate(const json& snapshot, long long input, long long output, long long cached) {
    if (!snapshot.is_object() || input < 0 || output < 0 ||
        (snapshot.contains("currency") && !(snapshot["currency"].is_string() && snapshot["currency"] == "USD")))
        return std::nullopt;
    const json* prices = &snapshot;
    long long threshold = -1;
    if (snapshot.contains("context_tiers") && snapshot["context_tiers"].is_array())
        for (const auto& tier : snapshot["context_tiers"]) {
            if (!tier.is_object() || !tier.contains("above_input_tokens") || !tier["above_input_tokens"].is_number_integer())
                continue;
            const auto boundary = tier["above_input_tokens"].get<long long>();
            if (boundary >= 0 && boundary > threshold && input > boundary) {
                prices = &tier;
                threshold = boundary;
            }
        }
    if (!rate(*prices, "input_per_million") || !rate(*prices, "output_per_million"))
        return std::nullopt;
    cached = std::clamp(cached, 0LL, input);
    const double input_rate = (*prices)["input_per_million"].get<double>();
    const double cached_rate =
        rate(*prices, "cached_input_per_million") ? (*prices)["cached_input_per_million"].get<double>() : input_rate;
    const double amount =
        ((input - cached) * input_rate + cached * cached_rate + output * (*prices)["output_per_million"].get<double>()) / 1000000.0;
    return std::isfinite(amount) ? std::optional<double>(amount) : std::nullopt;
}

long long usage_cached_tokens(const json& usage) {
    if (!usage.is_object())
        return 0;
    for (const char* details : {"prompt_tokens_details", "input_tokens_details"})
        if (usage.contains(details) && usage[details].is_object() && usage[details].contains("cached_tokens"))
            return tokens(usage[details], {"cached_tokens"});
    return tokens(usage, {"cached_tokens", "cache_read_input_tokens"});
}

long long usage_input_tokens(const json& usage) {
    if (!usage.is_object() || !token_field(usage, {"prompt_tokens", "input_tokens"}))
        return -1;
    long long input = tokens(usage, {"prompt_tokens", "input_tokens"});
    if (anthropic_cache_fields(usage))
        input += tokens(usage, {"cache_read_input_tokens"}) + cache_write_tokens(usage);
    return input;
}

json request_usage_details(const json& identity, const json& raw_usage) {
    const json usage = raw_usage.is_object() ? raw_usage : json::object();
    json result = identity.is_object() ? identity : json::object();
    result["schema_version"] = 2;
    if (!result.contains("model"))
        result["model"] = "";
    if (!result.contains("provider"))
        result["provider"] = "";
    const std::string billing = result.value("billing_kind", "unknown");
    result["billing_kind"] = billing;
    const long long input = std::max(0LL, usage_input_tokens(usage));
    const long long output = tokens(usage, {"completion_tokens", "output_tokens"});
    const auto cache_creation = usage.value("cache_creation", json{});
    const long long write_5m = tokens(cache_creation, {"ephemeral_5m_input_tokens"});
    const long long write_1h = tokens(cache_creation, {"ephemeral_1h_input_tokens"});
    const auto cache_write = cache_write_tokens(usage);
    const long long cached = std::min(usage_cached_tokens(usage), input);
    const long long total = usage.contains("total_tokens") ? tokens(usage, {"total_tokens"}) : input + output;
    const bool breakdown =
        token_field(usage, {"prompt_tokens", "input_tokens"}) && token_field(usage, {"completion_tokens", "output_tokens"});
    const bool measured = token_field(usage, {"total_tokens"}) || breakdown;
    result["tokens"] = {{"input", input}, {"output", output}, {"cached", cached}, {"total", total}, {"measured", measured}};
    json estimate = {
        {"status", billing == "subscription" ? "subscription" : "unknown_pricing"}, {"amount", nullptr}, {"currency", "USD"}};
    // An amount always names its source: what the provider reported charging,
    // a models.dev list price, a configured model_prices entry, or a local model.
    const auto reported = usage.value("cost", json());
    if (billing != "subscription" && reported.is_number() && std::isfinite(reported.get<double>()) && reported.get<double>() >= 0) {
        estimate.update({{"status", "estimated_api_cost"}, {"amount", reported}, {"cost_source", "reported"}});
        result["price_estimate"] = std::move(estimate);
        return result;
    }
    if (billing == "local") {
        estimate.update({{"status", "estimated_api_cost"}, {"amount", 0.0}, {"cost_source", "local"}});
        result["price_estimate"] = std::move(estimate);
        return result;
    }
    const auto snapshot = result.value("pricing_snapshot", json::object());
    auto prices = snapshot;
    long long threshold = -1;
    if (snapshot.is_object() && snapshot.contains("context_tiers") && snapshot["context_tiers"].is_array()) {
        for (const auto& tier : snapshot["context_tiers"]) {
            if (!tier.is_object() || !tier.contains("above_input_tokens") || !tier["above_input_tokens"].is_number_integer())
                continue;
            const auto boundary = tier["above_input_tokens"].get<long long>();
            if (boundary >= 0 && boundary > threshold && input > boundary) {
                prices = tier;
                threshold = boundary;
            }
        }
    }
    const bool split_writes = cache_creation.is_object() && write_5m + write_1h == cache_write &&
                              (write_5m == 0 || rate(prices, "cache_write_5m_per_million")) &&
                              (write_1h == 0 || rate(prices, "cache_write_1h_per_million"));
    if (billing == "api" && measured && breakdown && prices.is_object() &&
        (!snapshot.contains("currency") || (snapshot["currency"].is_string() && snapshot["currency"] == "USD")) &&
        rate(prices, "input_per_million") && rate(prices, "output_per_million") &&
        (cached == 0 || rate(prices, "cached_input_per_million")) &&
        (cache_write == 0 || split_writes || rate(prices, "cache_write_input_per_million")) && input >= cached + cache_write) {
        const double write_cost = cache_write == 0 ? 0
                                  : split_writes   ? (write_5m ? write_5m * prices["cache_write_5m_per_million"].get<double>() : 0) +
                                                       (write_1h ? write_1h * prices["cache_write_1h_per_million"].get<double>() : 0)
                                                 : cache_write * prices["cache_write_input_per_million"].get<double>();
        const double amount = ((input - cached - cache_write) * prices["input_per_million"].get<double>() +
                               output * prices["output_per_million"].get<double>() +
                               (cached ? cached * prices["cached_input_per_million"].get<double>() : 0) + write_cost) /
                              1000000.0;
        if (std::isfinite(amount)) {
            estimate["status"] = "estimated_api_cost";
            estimate["amount"] = amount;
            estimate["cost_source"] = snapshot.value("source", std::string()).rfind("models.dev", 0) == 0 ? "catalog" : "configured";
            if (threshold >= 0)
                estimate["context_tier_above_input_tokens"] = threshold;
        }
    } else if (!measured && billing != "subscription")
        estimate["status"] = "missing_usage";
    result["price_estimate"] = std::move(estimate);
    return result;
}
} // namespace nebula::runtime
