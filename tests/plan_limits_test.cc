// Plan windows: per-provider persistence, account changes, expiry, and the
// Codex x-codex-* response headers.
#include "auth/codex_auth.hpp"
#include "remote/antigravity_source.hpp"
#include "remote/codex_source.hpp"
#include "remote/plan_limit_sources.hpp"
#include "runtime/paths.hpp"
#include "runtime/usage/plan_limits.hpp"

#include <cassert>
#include <cstdlib>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <iostream>

using nebula::runtime::PlanWindow;

int main() {
    char temporary[] = "/tmp/nubols-plan-limits-XXXXXX";
    const auto root = mkdtemp(temporary);
    assert(root);
    nebula::runtime::configure_paths({root, std::string(root) + "/.nubols"});
    const long long now = std::time(nullptr);

    assert(nebula::runtime::plan_window_id(300) == "five_hour");
    assert(nebula::runtime::plan_window_id(10080) == "seven_day");
    assert(nebula::runtime::plan_window_id(60) == "60m");

    // Recorded windows persist (a later read sees them), expired ones are dropped.
    nebula::runtime::record_plan_windows(
        "claude-agent", {{"five_hour", 42.5, now + 3600, 300}, {"seven_day", 150.0, now + 86400, 10080}, {"old", 1.0, now - 5, 0}},
        "first@example.com");
    auto all = nebula::runtime::plan_windows();
    assert(all.size() == 2);
    auto claude = nebula::runtime::plan_windows("claude-agent");
    for (const auto& window : claude) {
        assert(!window.contains("provider"));
        if (window["id"] == "seven_day")
            assert(window["usedPercent"] == 100.0); // clamped
    }
    assert(std::filesystem::exists(std::string(root) + "/.nubols/cache/plan-limits.json"));

    // Another provider is independent; a different account replaces the old windows.
    nebula::runtime::record_plan_windows("codex", {{"five_hour", 10.0, now + 600, 300}});
    assert(nebula::runtime::plan_windows().size() == 3);
    nebula::runtime::retain_plan_account("claude-agent", "first@example.com");
    assert(nebula::runtime::plan_windows("claude-agent").size() == 2);
    nebula::runtime::retain_plan_account("claude-agent", "second@example.com");
    assert(nebula::runtime::plan_windows("claude-agent").empty());
    assert(nebula::runtime::plan_windows("codex").size() == 1);
    nebula::runtime::forget_plan_windows("codex");
    assert(nebula::runtime::plan_windows().empty());

    // A window that reset since it was reported stays listed as unused; one
    // that reset long ago, or of unknown length, is dropped.
    {
        std::ofstream saved(std::string(root) + "/.nubols/cache/plan-limits.json");
        saved
            << nebula::Json{{"codex",
                             {{"five_hour",
                               {{"id", "five_hour"}, {"usedPercent", 80.0}, {"resetsAt", now - 60}, {"windowMinutes", 300}}},
                              {"seven_day",
                               {{"id", "seven_day"}, {"usedPercent", 80.0}, {"resetsAt", now - 30 * 86400}, {"windowMinutes", 10080}}},
                              {"other", {{"id", "other"}, {"usedPercent", 80.0}, {"resetsAt", now - 60}}}}}}
                   .dump();
    }
    const auto reset = nebula::runtime::plan_windows();
    assert(reset.size() == 1);
    assert(reset[0]["id"] == "five_hour" && reset[0]["usedPercent"] == 0.0);
    assert(reset[0]["resetsAt"].get<long long>() - reset[0]["reportedAt"].get<long long>() == 300 * 60);
    nebula::runtime::forget_plan_windows("codex");

    // Codex headers: reset-at or reset-after-seconds; incomplete windows are skipped.
    const auto windows = codex_plan_windows({{"x-codex-primary-used-percent", "37.5"},
                                             {"x-codex-primary-window-minutes", "300"},
                                             {"x-codex-primary-reset-after-seconds", "120"},
                                             {"x-codex-secondary-used-percent", "8"},
                                             {"x-codex-secondary-window-minutes", "10080"},
                                             {"x-codex-secondary-reset-at", std::to_string(now + 5000)}},
                                            now);
    assert(windows.size() == 2);
    assert(windows[0].id == "five_hour" && windows[0].resets_at == now + 120 && *windows[0].used_percent == 37.5);
    assert(windows[1].id == "seven_day" && windows[1].resets_at == now + 5000 && *windows[1].used_percent == 8.0);
    assert(codex_plan_windows({{"x-codex-primary-used-percent", "12"}}, now).empty());
    assert(codex_plan_windows({{"x-codex-primary-window-minutes", "abc"}, {"x-codex-primary-reset-at", "1"}}, now).empty());

    // What each provider answers when asked for its limits.
    const auto chatgpt = chatgpt_usage_windows(nebula::Json::parse(R"({"plan_type":"plus","rate_limit":{"allowed":true,
        "primary_window":{"used_percent":37,"limit_window_seconds":18000,"reset_after_seconds":60,"reset_at":2000000000},
        "secondary_window":{"used_percent":8,"limit_window_seconds":604800,"reset_after_seconds":60,"reset_at":2000000100}},
        "additional_rate_limits":[{"limit_name":"Spark","metered_feature":"spark","rate_limit":{"primary_window":
        {"used_percent":5,"limit_window_seconds":18000,"reset_at":2000000200},"secondary_window":null}}]})"));
    assert(chatgpt.size() == 3 && chatgpt[0].id == "five_hour" && *chatgpt[0].used_percent == 37 && chatgpt[1].id == "seven_day");
    assert(chatgpt[2].id == "Spark:five_hour" && chatgpt[2].group == "Spark" && chatgpt[2].resets_at == 2000000200);
    const auto go = opencode_usage_windows(nebula::Json::parse(R"({"usage":{"rolling":{"status":"ok","percent":42,
        "resetsAt":"2026-10-24T17:00:00.000Z"},"weekly":{"status":"ok","percent":18,"resetsAt":"2026-10-26T00:00:00Z"},
        "monthly":{"status":"rate-limited","percent":100,"resetsAt":"2028-02-29T00:00:00Z"}}})"));
    assert(go.size() == 3 && go[0].id == "five_hour" && go[0].resets_at == 1792861200 && go[2].id == "43200m");
    assert(go[2].resets_at == 1835395200 && *go[2].used_percent == 100);
    const char* quota = R"({"command":{"name":"usage","data":{"groups":[{"name":"Gemini Models","buckets":[
        {"id":"gemini-weekly","window":"weekly","remaining_fraction":0.25,"reset_time":"2099-12-27T14:13:28Z"},
        {"id":"gemini-5h","window":"5h","remaining_fraction":1}]}]}}})";
    const auto agy = antigravity_usage_windows(nebula::Json::parse(quota), now);
    assert(agy.size() == 2 && agy[0].group == "Gemini Models" && *agy[0].used_percent == 75);
    assert(agy[1].id == "Gemini Models:five_hour" && *agy[1].used_percent == 0 && agy[1].resets_at == now + 18000);
    for (const char* odd : {"null", "[]", "{}", R"({"usage":[],"rate_limit":3,"command":{"data":{"groups":[1,{"buckets":[2]}]}}})"}) {
        const auto value = nebula::Json::parse(odd);
        assert(chatgpt_usage_windows(value).empty() && opencode_usage_windows(value).empty() &&
               antigravity_usage_windows(value, now).empty());
    }

    // Asking runs the CLI once a minute at most and records the answer.
    const std::string cli = std::string(root) + "/agy";
    std::ofstream(cli) << "#!/bin/sh\necho run >> " << root << "/runs\ncat <<'EOF'\n" << quota << "\nEOF\n";
    std::filesystem::permissions(cli, std::filesystem::perms::owner_all);
    setenv("NUBOLS_ANTIGRAVITY_CLI", cli.c_str(), 1);
    assert(plan_limit_providers() == std::vector<std::string>{"antigravity"});
    refresh_plan_limits(std::chrono::seconds(10));
    refresh_plan_limits(std::chrono::seconds(10));
    const auto recorded = nebula::runtime::plan_windows("antigravity");
    assert(recorded.size() == 2 && recorded[0]["group"] == "Gemini Models");
    assert(std::filesystem::file_size(std::string(root) + "/runs") == 4);

    // Checking the sign-in again keeps the limits it already knows.
    antigravity_forget_status();
    assert(nebula::runtime::plan_windows("antigravity").size() == 2);

    // The Codex CLI's sign-in is used only for the account Nubols is signed in to.
    const auto codex_home = std::string(root) + "/codex";
    setenv("CODEX_HOME", codex_home.c_str(), 1);
    std::filesystem::create_directories(codex_home);
    std::filesystem::create_directories(std::string(root) + "/.nubols/oauth");
    const std::string first = "h.eyJlbWFpbCI6ICJGaXJzdEBleGFtcGxlLmNvbSJ9.s",
                      second = "h.eyJlbWFpbCI6ICJzZWNvbmRAZXhhbXBsZS5jb20ifQ.s";
    std::ofstream(std::string(root) + "/.nubols/oauth/chatgpt-plan.json") << nebula::Json{{"id_token", first}};
    assert(!codex_cli_session());
    const auto sign_in = [&](const std::string& id_token) {
        std::ofstream(codex_home + "/auth.json")
            << nebula::Json{{"tokens", {{"id_token", id_token}, {"access_token", "token"}, {"account_id", "account"}}}};
    };
    sign_in(second);
    assert(!codex_cli_session());
    sign_in(first);
    assert(codex_cli_session() && codex_cli_session()->access_token == "token" && codex_cli_session()->account_id == "account");

    std::filesystem::remove_all(root);
    std::cout << "plan_limits_test: ok\n";
}
