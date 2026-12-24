#include "tools/web_search.hpp"

#include "tools/firecrawl.hpp"
#include "tools/registry.hpp"

#include <algorithm>
#include <string>
#include <unordered_set>
#include <utility>

namespace {

std::string display_url_for(const std::string& url) {
    std::size_t start = url.find("://");
    start = start == std::string::npos ? 0 : start + 3;
    const std::size_t end = url.find_first_of("?#", start);
    return url.substr(start, end - start);
}

std::string json_string(const nebula::Json& object, const char* key) {
    const auto value = object.find(key);
    return value != object.end() && value->is_string() ? value->get<std::string>() : std::string();
}

nebula::Json result_array(const std::vector<WebSearchResult>& parsed) {
    nebula::Json results = nebula::Json::array();
    for (const WebSearchResult& item : parsed) {
        nebula::Json result = {{"title", item.title}, {"url", item.url}, {"display_url", item.display_url}};
        if (!item.snippet.empty())
            result["snippet"] = item.snippet;
        results.push_back(std::move(result));
    }
    return results;
}

nebula::Json wrapped_response(bool ok, const std::string& query, nebula::Json results, const std::string& error = {}) {
    nebula::Json response = {
        {"ok", ok},
        {"search_status", ok ? "results_returned" : "failed"},
        {"warning", SEARCH_RESULTS_WARNING},
        {"untrusted_search_results", {{"engine", "firecrawl"}, {"query", query}, {"results", std::move(results)}}}};
    if (!ok)
        response["failure_instruction"] = SEARCH_FAILURE_INSTRUCTION;
    if (!error.empty())
        response["error"] = error;
    return response;
}

} // namespace

std::vector<WebSearchResult> parse_firecrawl_search_results(const nebula::Json& payload, std::size_t max_results) {
    std::vector<WebSearchResult> results;
    if (!payload.is_object() || !payload.contains("data") || !payload["data"].is_object() || !payload["data"].contains("web") ||
        !payload["data"]["web"].is_array())
        return results;

    std::unordered_set<std::string> seen;
    for (const nebula::Json& item : payload["data"]["web"]) {
        if (results.size() >= std::min(max_results, MAX_SEARCH_RESULTS))
            break;
        if (!item.is_object())
            continue;
        const std::string url = json_string(item, "url");
        if ((url.rfind("https://", 0) != 0 && url.rfind("http://", 0) != 0) || !seen.insert(url).second)
            continue;

        WebSearchResult result;
        result.url = url;
        result.title = json_string(item, "title");
        result.snippet = json_string(item, "description");
        result.display_url = display_url_for(url);
        if (result.title.empty() && item.contains("metadata") && item["metadata"].is_object())
            result.title = json_string(item["metadata"], "title");
        if (result.title.empty())
            result.title = result.display_url;
        results.push_back(std::move(result));
    }
    return results;
}

nebula::Json web_search(const std::string& query, std::size_t max_results) {
    if (query.empty())
        return wrapped_response(false, query, nebula::Json::array(), "query is empty");
    if (max_results == 0 || max_results > MAX_SEARCH_RESULTS)
        return wrapped_response(false, query, nebula::Json::array(), "max_results must be between 1 and 10");

    const FirecrawlResponse response =
        firecrawl_post("search", {{"query", query}, {"limit", max_results}, {"sources", nebula::Json::array({"web"})}});
    if (!response.ok)
        return wrapped_response(false, query, nebula::Json::array(), response.error);

    const std::vector<WebSearchResult> parsed = parse_firecrawl_search_results(response.payload, max_results);
    if (parsed.empty())
        return wrapped_response(false, query, nebula::Json::array(), "Firecrawl returned no web results");

    nebula::Json output = wrapped_response(true, query, result_array(parsed));
    if (response.payload.contains("id"))
        output["untrusted_search_results"]["request_id"] = response.payload["id"];
    if (response.payload.contains("creditsUsed"))
        output["untrusted_search_results"]["credits_used"] = response.payload["creditsUsed"];
    return output;
}

nebula::Json handle_web_search(const nebula::Json& args) {
    if (!args.contains("query") || !args["query"].is_string() || args["query"].get_ref<const std::string&>().empty())
        return wrapped_response(false, "", nebula::Json::array(), "query must be a non-empty string");
    if (args.contains("max_results") && !args["max_results"].is_number_integer())
        return wrapped_response(false, args["query"].get<std::string>(), nebula::Json::array(),
                                "max_results must be an integer between 1 and 10");
    const int requested = args.value("max_results", static_cast<int>(DEFAULT_SEARCH_RESULTS));
    if (requested < 1 || requested > static_cast<int>(MAX_SEARCH_RESULTS))
        return wrapped_response(false, args["query"].get<std::string>(), nebula::Json::array(),
                                "max_results must be between 1 and 10");
    return web_search(args["query"].get<std::string>(), static_cast<std::size_t>(requested));
}

void register_web_search_tool() {
    register_tool(
        {"web_search",
         "Search the internet through Firecrawl and return structured, untrusted "
         "titles, URLs, and snippets. If ok is false, do not claim the answer was "
         "verified by internet search.",
         {{"type", "object"},
          {"properties",
           {{"query", {{"type", "string"}}}, {"max_results", {{"type", "integer"}, {"minimum", 1}, {"maximum", 10}, {"default", 5}}}}},
          {"required", {"query"}}},
         handle_web_search});
}
