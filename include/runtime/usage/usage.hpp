#pragma once
#include "util/json.hpp"
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>
namespace nebula::runtime {
// Capture identity and configured rates before sending a provider request.
nebula::Json request_usage_identity(const std::string& provider, const std::string& model, const std::string& endpoint = {});
// Input tokens a request consumed, including cache reads and writes; -1 when
// the usage has no input count. Anthropic-style usage (Claude Code, Messages
// API) reports cache_read_input_tokens and cache_creation_input_tokens beside
// input_tokens; OpenAI-style usage already includes cached input.
long long usage_input_tokens(const nebula::Json& usage);
// Input tokens served from the prompt cache.
long long usage_cached_tokens(const nebula::Json& usage);
// Enrich a ledger record using its captured rates, never today's model/settings.
nebula::Json request_usage_details(const nebula::Json& identity, const nebula::Json& usage);
// What measured tokens would cost at a price snapshot's API list rates (USD),
// or nullopt when the snapshot lacks input/output rates. Used to show plan
// (subscription) usage at API prices; cache writes are not billed separately.
std::optional<double> list_price_estimate(const nebula::Json& snapshot, long long input, long long output, long long cached);
// Aggregate saved and live session ledgers. No rendering or network access.
nebula::Json usage_snapshot(int days = 7, long long now = 0);
// Estimated API dollars spent today (local time) across every saved chat.
double usage_cost_today();
// Persist compact statistics independently of conversation history.
bool record_usage_event(const std::string& session, const nebula::Json& event);
// The local day whose file holds the record; empty for an undated one.
std::string usage_day(const nebula::Json& event);
// One chat's records in the files of `days`, oldest first.
nebula::Json session_usage_events(const std::string& session, const nebula::Json& days);
// Files the records of a renamed chat under its new name.
void rename_usage_session(const std::string& from, const std::string& to, const nebula::Json& days);
bool record_usage_events_batch(const std::vector<std::pair<std::string, nebula::Json>>& events);
void clear_usage_statistics();
// Internal consistent record/cutoff snapshot, without session locks.
struct UsageLedger {
    std::vector<std::shared_ptr<const nebula::Json>> days; // Each day's records by event id
    long long cleared_at_ms = 0;
};
UsageLedger usage_ledger_snapshot(int days = 0, long long now = 0);
nebula::Json usage_dashboard_snapshot(int days = 30, long long now = 0);
} // namespace nebula::runtime
