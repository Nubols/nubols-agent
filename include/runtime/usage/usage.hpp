#pragma once
#include "json.hpp"
#include <optional>
#include <string>
#include <utility>
#include <vector>
namespace nebula::runtime {
// Capture identity and configured rates before sending a provider request.
nlohmann::json request_usage_identity(const std::string& provider, const std::string& model, const std::string& endpoint = {});
// Input tokens a request consumed, including cache reads and writes; -1 when
// the usage has no input count. Anthropic-style usage (Claude Code, Messages
// API) reports cache_read_input_tokens and cache_creation_input_tokens beside
// input_tokens; OpenAI-style usage already includes cached input.
long long usage_input_tokens(const nlohmann::json& usage);
// Input tokens served from the prompt cache.
long long usage_cached_tokens(const nlohmann::json& usage);
// Enrich a ledger record using its captured rates, never today's model/settings.
nlohmann::json request_usage_details(const nlohmann::json& identity, const nlohmann::json& usage);
// What measured tokens would cost at a price snapshot's API list rates (USD),
// or nullopt when the snapshot lacks input/output rates. Used to show plan
// (subscription) usage at API prices; cache writes are not billed separately.
std::optional<double> list_price_estimate(const nlohmann::json& snapshot, long long input, long long output, long long cached);
// Aggregate saved and live session ledgers. No rendering or network access.
nlohmann::json usage_snapshot(int days = 7, long long now = 0);
// Estimated API dollars spent today (local time) across every saved chat.
double usage_cost_today();
// Persist compact statistics independently of conversation history.
bool record_usage_event(const std::string& session, const nlohmann::json& event);
bool record_usage_events_batch(const std::vector<std::pair<std::string, nlohmann::json>>& events);
void clear_usage_statistics();
// Internal consistent record/cutoff snapshot, without session locks.
nlohmann::json usage_ledger_snapshot(int days = 0, long long now = 0);
nlohmann::json usage_dashboard_snapshot(int days = 30, long long now = 0);
} // namespace nebula::runtime
