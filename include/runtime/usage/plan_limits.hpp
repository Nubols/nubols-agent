#pragma once

#include "util/json.hpp"

#include <optional>
#include <string>
#include <vector>

// Subscription plan limits as providers last reported them (Claude Code's
// five-hour and weekly windows, Codex's primary and secondary windows). Kept
// per provider in <nubols-dir>/cache/plan-limits.json so they survive restarts;
// expired windows are never returned.
namespace nebula::runtime {

struct PlanWindow {
    std::string id;                     // "five_hour", "seven_day", or "<minutes>m"; "<group>:" before it in a group
    std::optional<double> used_percent; // 0..100
    long long resets_at = 0;            // Unix seconds
    int window_minutes = 0;             // 0 when unknown
    std::string group{};                // the models it covers, when a plan has several sets of limits
};

// The conventional id for a window length: 300 minutes is "five_hour",
// 10080 is "seven_day", anything else "<minutes>m".
std::string plan_window_id(int window_minutes);

// Replaces the windows reported for these ids; other ids of the provider stay.
// `account` identifies the signed-in account (stored hashed): windows recorded
// for a different account are dropped first. Empty means unknown.
void record_plan_windows(const std::string& provider, const std::vector<PlanWindow>& windows, const std::string& account = {});

// Drops the provider's windows when they were recorded for another account.
void retain_plan_account(const std::string& provider, const std::string& account);

// Drops a provider's windows, for example when its account changes.
void forget_plan_windows(const std::string& provider);

// Known windows: [{provider, id, group?, usedPercent?, resetsAt, windowMinutes?, reportedAt}].
// One that reset since it was reported is listed as unused for a week.
nebula::Json plan_windows();

// Known windows of one provider, without the provider field (the shape of
// the older claudeUsageWindows field).
nebula::Json plan_windows(const std::string& provider);

} // namespace nebula::runtime
