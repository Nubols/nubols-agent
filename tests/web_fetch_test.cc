#include "firecrawl_test_server.hpp"
#include "runtime/paths.hpp"

#include "tools/web_fetch.hpp"
#include <filesystem>
#include <unistd.h>

#include <cstdlib>
#include <iostream>
#include <string>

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
    char scratch[] = "/tmp/nubols-web-fetch-test-XXXXXX";
    if (mkdtemp(scratch) == nullptr)
        return 1;
    const std::string scratch_root = scratch;
    std::filesystem::create_directories(scratch_root + "/workspace/.nubols");
    nebula::runtime::configure_paths({scratch_root + "/workspace", scratch_root + "/workspace/.nubols"});

    nebula::Json invalid = handle_web_fetch({{"url", "file:///etc/passwd"}});
    require(!invalid.value("ok", true), "non-HTTP fetch URLs are rejected");

    const std::string markdown = "# Firecrawl page\n\n" + std::string(MAX_TOOL_OUTPUT + 1000, 'x');
    const nebula::Json success_payload = {{"success", true},
                                          {"data",
                                           {{"markdown", markdown},
                                            {"metadata",
                                             {{"title", "Fetched title"},
                                              {"url", "https://example.com/final"},
                                              {"statusCode", 200},
                                              {"contentType", "text/html; charset=utf-8"}}}}},
                                          {"creditsUsed", 1},
                                          {"id", "scrape-request"}};
    FirecrawlTestServer server(success_payload.dump());
    ::setenv("NUBOLS_FIRECRAWL_API_URL", (server.base_url() + "/v2").c_str(), 1);
    ::setenv("NUBOLS_FIRECRAWL_API_KEY", "test-firecrawl-key", 1);

    const nebula::Json response = web_fetch("https://example.com/source");
    require(response.value("ok", false) && response["backend"] == "firecrawl", "web_fetch returns a successful Firecrawl result");
    require(response["url"] == "https://example.com/final" && response["status"] == 200 && response["title"] == "Fetched title",
            "web_fetch projects Firecrawl target metadata");
    require(response["format"] == "markdown" && response.value("truncated", false) &&
                response["text"].get_ref<const std::string&>().size() <= MAX_TOOL_OUTPUT,
            "web_fetch returns bounded Markdown");
    require(response["credits_used"] == 1 && response["request_id"] == "scrape-request",
            "web_fetch retains Firecrawl request accounting metadata");

    const CapturedHttpRequest request = server.request();
    require(request.method == "POST" && request.path == "/v2/scrape", "web_fetch calls Firecrawl v2 scrape directly");
    require(request.headers.find("Authorization: Bearer test-firecrawl-key") != std::string::npos,
            "configured Firecrawl key is sent as a bearer token");
    const nebula::Json request_body = nebula::Json::parse(request.body);
    require(request_body["url"] == "https://example.com/source" && request_body["formats"] == nebula::Json::array({"markdown"}) &&
                request_body["onlyMainContent"] == true,
            "web_fetch sends the documented Firecrawl scrape body");

    ::unsetenv("NUBOLS_FIRECRAWL_API_KEY");
    ::unsetenv("NUBOLS_FIRECRAWL_API_URL");

    FirecrawlTestServer limited(R"({"success":false,"error":"Keyless rate limit exceeded"})", "429 Too Many Requests");
    ::setenv("NUBOLS_FIRECRAWL_API_URL", limited.base_url().c_str(), 1);
    const nebula::Json failed = web_fetch("https://example.com/rate-limited");
    const std::string error = failed.value("error", "");
    require(!failed.value("ok", true) && failed["status"] == 429 && error.rfind("Keyless rate limit exceeded", 0) == 0 &&
                error.find("/auth firecrawl") != std::string::npos,
            "Firecrawl HTTP errors remain actionable at the tool boundary and suggest /auth firecrawl");
    ::unsetenv("NUBOLS_FIRECRAWL_API_URL");

    if (const char* live_url = std::getenv("NUBOLS_LIVE_FETCH_URL"); live_url && *live_url) {
        const nebula::Json live = web_fetch(live_url);
        require(live.value("ok", false), "live keyless Firecrawl scrape succeeds: " + live.value("error", ""));
        require(live.value("backend", "") == "firecrawl" && !live.value("text", "").empty(),
                "live keyless scrape returns Firecrawl Markdown");
    }

    std::cout << "PASS: web_fetch Firecrawl contract, auth, and bounds\n";
    return 0;
}
