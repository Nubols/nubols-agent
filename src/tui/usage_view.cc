#include "tui/usage_view.hpp"
#include "platform/process.hpp"
#include "tui/colors.hpp"
#include "tui/fields.hpp"
#include <algorithm>
#include <cmath>
#include <ctime>
#include <iomanip>
#include <iostream>
#include <sstream>
#include <vector>

namespace {
using json = nlohmann::json;
std::string number(long long value) {
    auto text = std::to_string(value);
    for (int i = int(text.size()) - 3; i > 0; i -= 3)
        text.insert(size_t(i), ",");
    return text;
}
std::string money(double value) {
    std::ostringstream out;
    out << '$' << std::fixed << std::setprecision(value > 0 && value < .01 ? 6 : 2) << value;
    return out.str();
}
std::string short_date(const std::string& date, int current_year) {
    static const char* months[] = {"Jan", "Feb", "Mar", "Apr", "May", "Jun", "Jul", "Aug", "Sep", "Oct", "Nov", "Dec"};
    std::tm t{};
    std::istringstream in(date);
    in >> std::get_time(&t, "%Y-%m-%d");
    if (in.fail() || t.tm_mon < 0 || t.tm_mon > 11)
        return date;
    std::ostringstream out;
    out << months[t.tm_mon] << ' ' << std::setfill('0') << std::setw(2) << t.tm_mday;
    if (t.tm_year + 1900 != current_year)
        out << " '" << std::setw(2) << (t.tm_year + 1900) % 100;
    return out.str();
}
int weekday(const std::string& date) {
    std::tm t{};
    std::istringstream in(date);
    in >> std::get_time(&t, "%Y-%m-%d");
    t.tm_isdst = -1;
    std::mktime(&t);
    return (t.tm_wday + 6) % 7;
}
} // namespace
void tui::render_usage(const nlohmann::json& snapshot) {
    const auto daily = snapshot.value("daily", json::array());
    if (daily.empty())
        return;
    const bool costs = snapshot.value("costs", false);
    const int days = int(daily.size());
    const char* gray = c(kGray);
    const char* blue = c(kBlue);
    const char* reset = c(kReset);
    long long total = 0, input = 0, output = 0, cached = 0, measured = 0, missing = 0;
    long long priced = 0, unknown = 0, subscription = 0, reported = 0, catalog = 0, configured = 0, free_local = 0;
    long long plan_priced = 0;
    double dollars = 0, plan_dollars = 0, peak = 0;
    std::vector<double> values;
    for (const auto& day : daily) {
        total += day.value("tokens", 0LL);
        input += day.value("input", 0LL);
        output += day.value("output", 0LL);
        cached += day.value("cached", 0LL);
        measured += day.value("measured_requests", 0LL);
        missing += day.value("missing_usage_requests", 0LL);
        priced += day.value("priced_requests", 0LL);
        unknown += day.value("unknown_pricing_requests", 0LL);
        subscription += day.value("subscription_requests", 0LL);
        reported += day.value("reported_cost_requests", 0LL);
        catalog += day.value("catalog_cost_requests", 0LL);
        configured += day.value("configured_cost_requests", 0LL);
        free_local += day.value("local_requests", 0LL);
        dollars += day.value("estimated_api_cost", 0.0);
        plan_priced += day.value("plan_priced_requests", 0LL);
        plan_dollars += day.value("plan_api_cost", 0.0);
        values.push_back(costs ? day.value("estimated_api_cost", 0.0) : double(day.value("tokens", 0LL)));
        peak = std::max(peak, values.back());
    }
    std::cout << gray << "Usage" << c(kWhite) << "  " << (costs ? "Estimated API costs" : "Measured tokens") << " · last " << days
              << " days · all sessions" << reset << "\n\n";
    if (costs) {
        print_fields("Estimate",
                     {field_value(priced ? money(dollars) + " USD" : "Unknown"), field_value(number(priced) + " priced requests")});
        // Where priced amounts came from, so estimates are not mistaken for billed amounts.
        std::vector<std::string> sources;
        if (reported)
            sources.push_back(field_value(number(reported) + " reported by provider"));
        if (catalog)
            sources.push_back(field_value(number(catalog) + " list price (models.dev)"));
        if (configured)
            sources.push_back(field_value(number(configured) + " your rates"));
        if (free_local)
            sources.push_back(field_value(number(free_local) + " local (free)"));
        if (!sources.empty())
            print_fields("Sources", sources);
        print_fields("Unknown", {field_value(number(unknown) + " requests excluded")});
        // Plan requests are covered by the subscription; show what they would cost at API list prices.
        print_fields("Plans", {field_value(number(subscription) + " subscription requests"),
                               field_value(plan_priced ? "~" + money(plan_dollars) + " USD at API prices" : "tokens only")});
    } else {
        print_fields("Measured", {field_value(number(total) + " tokens"), field_value(number(input) + " in"),
                                  field_value(number(output) + " out")});
        print_fields("Cached", {field_value(number(cached) + " tokens"),
                                field_value(std::to_string(input ? int(std::round(100.0 * cached / input)) : 0) + "% of input")});
        print_fields("Requests",
                     {field_value(number(measured) + " measured"), field_value(number(missing) + " with unknown token usage")});
    }
    for (const auto& plan : snapshot.value("subscriptions", json::array())) {
        std::vector<std::string> fields;
        fields.push_back(field_value(number(plan.value("requests", 0LL)) + " requests"));
        fields.push_back(field_value(plan.value("measuredRequests", 0LL) ? number(plan.value("totalTokens", 0LL)) + " reported tokens"
                                                                         : "token usage unknown"));
        if (plan.value("pricedRequests", 0LL))
            fields.push_back(field_value("~" + money(plan.value("estimatedApiCost", 0.0)) + " at API prices"));
        const auto missing_usage = plan.value("missingUsageRequests", 0LL);
        if (missing_usage)
            fields.push_back(field_value(number(missing_usage) + " without usage"));
        print_fields(plan.value("provider", "unknown") + " plan", fields);
    }
    for (const auto& window : snapshot.value("planWindows", snapshot.value("claudeUsageWindows", json::array()))) {
        const auto group = window.value("group", std::string{});
        auto id = window.value("id", std::string{});
        if (!group.empty())
            id = id.substr(group.size() + 1);
        const auto provider = window.value("provider", std::string("claude-agent"));
        const std::string plan = provider == "codex"          ? "Codex"
                                 : provider == "claude-agent" ? "Claude"
                                 : provider == "antigravity"  ? "Antigravity"
                                 : provider == "opencode-go"  ? "OpenCode Go"
                                                              : provider;
        const auto reset_at = static_cast<std::time_t>(window.value("resetsAt", 0LL));
        char reset_time[64]{};
        if (reset_at > 0) {
            std::tm local = nebula::platform::local_time(reset_at);
            std::strftime(reset_time, sizeof(reset_time), "%a %H:%M", &local);
        }
        std::vector<std::string> fields;
        if (window.contains("usedPercent") && window["usedPercent"].is_number())
            fields.push_back(field_value(std::to_string(int(std::round(window["usedPercent"].get<double>()))) + "% used"));
        if (!group.empty())
            fields.push_back(field_value(group));
        if (*reset_time)
            fields.push_back(field_value(std::string("resets ") + reset_time));
        print_fields(plan + (id == "five_hour"   ? " 5-hour"
                             : id == "seven_day" ? " weekly"
                             : id == "43200m"    ? " monthly"
                                                 : " " + id),
                     fields);
    }
    const auto legacy = snapshot.value("undated_legacy_requests", 0LL);
    if (legacy)
        print_fields("History", {field_value(number(legacy) + " undated requests excluded")});
    std::cout << '\n';
    const auto columns = std::max(size_t(12), field_columns());
    auto date = [&](size_t i) {
        return daily[i].value("date", std::string{});
    };
    const auto now = std::time(nullptr);
    std::tm local = nebula::platform::local_time(now);
    auto label = [&](size_t i) {
        return short_date(date(i), local.tm_year + 1900);
    };
    auto unknown_day = [&](size_t i) {
        return costs ? daily[i].value("unknown_pricing_requests", 0LL) > 0 : daily[i].value("missing_usage_requests", 0LL) > 0;
    };
    bool shown_unknown = false, shown_subscription = false;
    auto marks = [&](bool partial, bool plans) {
        shown_unknown = shown_unknown || partial;
        shown_subscription = shown_subscription || plans;
        std::cout << gray << (partial ? "*" : "") << (plans ? "º" : "") << reset;
    };
    if (days <= 7) {
        size_t label_width = 0, value_width = 0;
        std::vector<std::string> displayed;
        for (size_t i = 0; i < daily.size(); ++i) {
            label_width = std::max(label_width, label(i).size());
            const bool unknown_only = unknown_day(i) && (costs ? daily[i].value("priced_requests", 0LL) == 0
                                                               : daily[i].value("measured_requests", 0LL) == 0);
            displayed.push_back(unknown_only ? "unknown" : costs ? money(values[i]) : number(daily[i].value("tokens", 0LL)));
            value_width = std::max(value_width, displayed.back().size());
        }
        const size_t overhead = label_width + value_width + 5;
        const int width = int(std::min(size_t(24), columns > overhead ? columns - overhead : size_t(1)));
        for (size_t i = 0; i < daily.size(); ++i) {
            const int length = peak > 0 && values[i] > 0 ? std::max(1, int(std::round(values[i] / peak * width))) : 0;
            const bool partial = unknown_day(i) && displayed[i] != "unknown";
            std::cout << gray << std::left << std::setw(int(label_width)) << label(i) << "  " << blue;
            for (int j = 0; j < length; ++j)
                std::cout << "━";
            std::cout << std::string(size_t(width - length), ' ') << ' ' << c(kWhite) << std::right << std::setw(int(value_width))
                      << displayed[i] << reset;
            marks(partial, costs && daily[i].value("subscription_requests", 0LL) > 0);
            std::cout << '\n';
        }
        std::cout << '\n';
    } else if (days <= 30) {
        const char* blocks[] = {" ", "▁", "▂", "▃", "▄", "▅", "▆", "▇", "█"};
        const size_t panel = std::min(size_t(days), columns);
        for (size_t start = 0; start < daily.size(); start += panel) {
            const size_t end = std::min(daily.size(), start + panel);
            for (int band : {8, 0}) {
                std::cout << blue;
                for (size_t i = start; i < end; ++i) {
                    int height = peak > 0 && values[i] > 0 ? std::max(1, int(std::round(values[i] / peak * 16))) : 0;
                    if (band == 0 && height == 0)
                        std::cout << gray << "▁" << blue;
                    else
                        std::cout << blocks[std::clamp(height - band, 0, 8)];
                }
                std::cout << reset << '\n';
            }
            const auto left = label(start), right = label(end - 1);
            const size_t span = end - start;
            std::cout << gray << left;
            if (span >= left.size() + right.size() + 1)
                std::cout << std::string(span - left.size() - right.size(), ' ') << right;
            else
                std::cout << '\n' << std::string(span > right.size() ? span - right.size() : 0, ' ') << right;
            std::cout << reset << '\n';
        }
    } else {
        const int offset = weekday(date(0));
        const int weeks = (offset + days + 6) / 7;
        const int panel_weeks = std::max(1, int((columns - 6) / 2));
        const char* labels[] = {"Mon", "Tue", "Wed", "Thu", "Fri", "Sat", "Sun"};
        const char* cells[] = {"  ", "░░", "▒▒", "▓▓", "██"};
        for (int start = 0; start < weeks; start += panel_weeks) {
            const int end = std::min(weeks, start + panel_weeks);
            const int first = std::max(0, start * 7 - offset), last = std::min(days - 1, end * 7 - offset - 1);
            std::string months(size_t((end - start) * 2), ' ');
            int occupied = -1;
            for (int day = first; day <= last; ++day) {
                const auto d = date(size_t(day));
                if (day != first && d.substr(8, 2) != "01")
                    continue;
                std::string month = short_date(d, local.tm_year + 1900).substr(0, 3);
                if (std::stoi(d.substr(0, 4)) != local.tm_year + 1900)
                    month += " '" + d.substr(2, 2);
                int position = ((offset + day) / 7 - start) * 2;
                position = std::min(position, int(columns - 6) - int(month.size()));
                if (position <= occupied)
                    continue;
                if (months.size() < size_t(position) + month.size())
                    months.resize(size_t(position) + month.size(), ' ');
                months.replace(size_t(position), month.size(), month);
                occupied = position + int(month.size()) - 1;
            }
            while (!months.empty() && months.back() == ' ')
                months.pop_back();
            std::cout << gray << "      " << months << reset << '\n';
            for (int row = 0; row < 7; ++row) {
                std::cout << gray << labels[row] << "   ";
                for (int week = start; week < end; ++week) {
                    const int index = week * 7 + row - offset;
                    if (index < 0 || index >= days) {
                        std::cout << "  ";
                        continue;
                    }
                    const auto i = size_t(index);
                    if (values[i] == 0 && unknown_day(i))
                        std::cout << gray << "??" << reset;
                    else if (values[i] == 0)
                        std::cout << c(kEmptyFill) << "  " << reset;
                    else {
                        const int level = std::clamp(int(std::ceil(values[i] / peak * 4)), 1, 4);
                        std::cout << blue << cells[level] << reset;
                    }
                }
                std::cout << reset << '\n';
            }
            std::cout << '\n';
        }
        std::cout << gray << "Less  " << c(kEmptyFill) << "  " << reset << blue << "░░▒▒▓▓██" << gray << " More" << reset << '\n';
    }
    std::cout << gray << "Daily " << (costs ? "estimated API cost" : "measured tokens") << " · peak "
              << (costs ? money(peak) : number(static_cast<long long>(peak)));
    marks(costs ? unknown > 0 : missing > 0, costs && subscription > 0);
    std::cout << reset << '\n';
    if (shown_unknown)
        std::cout << gray << "* Includes requests with unknown usage/pricing" << reset << '\n';
    if (shown_subscription)
        std::cout << gray << "º Costs exclude subscription charges" << reset << '\n';
}
