#include "auth/firecrawl_auth.hpp"
#include "firecrawl_test_server.hpp"
#include "runtime/paths.hpp"
#include "tools/web_search.hpp"

#include <filesystem>
#include <unistd.h>

#include <cstdlib>
#include <iostream>
#include <string>
#include <vector>

namespace {

void require(bool condition, const std::string& message) {
    if (condition)
        return;
    std::cerr << "FAIL: " << message << "\n";
    std::exit(1);
}

} // namespace

int main() {
    // Isolate stored credentials from the developer's real Nubols directory.
    char scratch[] = "/tmp/nubols-web-search-test-XXXXXX";
    require(mkdtemp(scratch) != nullptr, "temporary Nubols directory");
    const std::string root = scratch;
    std::filesystem::create_directories(root + "/workspace/.nubols/oauth");
    nebula::runtime::configure_paths({root + "/workspace", root + "/workspace/.nubols"});

    const nebula::Json fixture = {
        {"success", true},
        {"data",
         {{"web", nebula::Json::array({{{"title", "Firecrawl docs"},
                                        {"url", "https://docs.firecrawl.dev/introduction"},
                                        {"description", "Official introduction."}},
                                       {{"metadata", {{"title", "Metadata title"}}}, {"url", "https://example.com/page?x=1"}},
                                       {{"title", "Duplicate"}, {"url", "https://example.com/page?x=1"}},
                                       {{"title", 42}, {"url", 99}},
                                       {{"title", "Invalid"}, {"url", "ftp://example.com/file"}}})}}}};
    const std::vector<WebSearchResult> parsed = parse_firecrawl_search_results(fixture, 10);
    require(parsed.size() == 2, "Firecrawl parser filters duplicate and non-HTTP results");
    require(parsed[0].title == "Firecrawl docs" && parsed[0].snippet == "Official introduction." &&
                parsed[0].display_url == "docs.firecrawl.dev/introduction",
            "Firecrawl parser returns structured search fields");
    require(parsed[1].title == "Metadata title" && parsed[1].display_url == "example.com/page",
            "Firecrawl parser uses metadata title and strips query display text");

    nebula::Json invalid = handle_web_search({{"query", ""}});
    require(!invalid.value("ok", true), "empty query is rejected");
    require(invalid.value("warning", "") == SEARCH_RESULTS_WARNING, "search responses retain the untrusted-content warning");
    require(invalid.value("failure_instruction", "") == SEARCH_FAILURE_INSTRUCTION,
            "failed searches forbid presenting memory as verified results");

    FirecrawlTestServer server(R"JSON({
      "success": true,
      "data": {"web": [
        {"title":"One","url":"https://one.example/a","description":"First"},
        {"title":"Two","url":"https://two.example/b","description":"Second"}
      ]},
      "creditsUsed": 2,
      "id": "search-request"
    })JSON");
    ::setenv("NUBOLS_FIRECRAWL_API_URL", server.base_url().c_str(), 1);
    ::unsetenv("NUBOLS_FIRECRAWL_API_KEY");
    ::setenv("FIRECRAWL_API_KEY", "unrelated-program-key", 1);

    const nebula::Json response = web_search("test query", 2);
    require(response.value("ok", false), "keyless Firecrawl search succeeds");
    require(response["untrusted_search_results"]["engine"] == "firecrawl" &&
                response["untrusted_search_results"]["results"].size() == 2,
            "search output identifies Firecrawl and returns requested results");
    require(response["untrusted_search_results"]["request_id"] == "search-request" &&
                response["untrusted_search_results"]["credits_used"] == 2,
            "search output retains Firecrawl request accounting metadata");

    const CapturedHttpRequest request = server.request();
    require(request.method == "POST" && request.path == "/v2/search", "web_search calls Firecrawl v2 search directly");
    require(request.headers.find("Authorization:") == std::string::npos, "keyless search omits the authorization header");
    const nebula::Json request_body = nebula::Json::parse(request.body);
    require(request_body["query"] == "test query" && request_body["limit"] == 2 &&
                request_body["sources"] == nebula::Json::array({"web"}),
            "web_search sends the documented Firecrawl request body");

    {
        // A refused keyless request tells the agent how the user can add a key.
        FirecrawlTestServer limited(R"JSON({"success":false,"error":"Rate limit exceeded"})JSON", "429 Too Many Requests");
        ::setenv("NUBOLS_FIRECRAWL_API_URL", limited.base_url().c_str(), 1);
        const auto refused = web_search("rate limited", 1);
        require(!refused.value("ok", true) && refused.value("error", "").find("/auth firecrawl") != std::string::npos,
                "keyless refusal suggests /auth firecrawl: " + refused.value("error", ""));
    }
    {
        // A key saved by /auth firecrawl is sent and replaces the keyless hint.
        require(firecrawl_save_api_key("fc-stored-test"), "Firecrawl key is stored");
        FirecrawlTestServer limited(R"JSON({"success":false,"error":"Rate limit exceeded"})JSON", "429 Too Many Requests");
        ::setenv("NUBOLS_FIRECRAWL_API_URL", limited.base_url().c_str(), 1);
        const auto refused = web_search("rate limited", 1);
        require(refused.value("error", "").find("/auth firecrawl") == std::string::npos,
                "configured keys get the plain provider error");
        require(limited.request().headers.find("Authorization: Bearer fc-stored-test") != std::string::npos,
                "stored Firecrawl key is sent as a bearer token");
        firecrawl_clear_credentials();
        require(firecrawl_api_key().empty(), "clearing the stored key restores keyless search");
    }
    std::filesystem::remove_all(root);

    ::unsetenv("NUBOLS_FIRECRAWL_API_URL");
    ::unsetenv("FIRECRAWL_API_KEY");
    if (const char* live = std::getenv("NUBOLS_LIVE_SEARCH_TEST"); live && std::string(live) == "1") {
        const nebula::Json live_response = web_search("Firecrawl API documentation", 1);
        require(live_response.value("ok", false), "live keyless Firecrawl search succeeds: " + live_response.value("error", ""));
        require(live_response["untrusted_search_results"]["results"].size() == 1, "live keyless search returns one result");
    }
    std::cout << "PASS: web_search Firecrawl contract and safeguards\n";
    return 0;
}
