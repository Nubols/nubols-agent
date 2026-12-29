#include "tools/firecrawl.hpp"
#include "platform/tls.hpp"

#include "auth/firecrawl_auth.hpp"
#include "runtime/execution/run_context.hpp"

#include <curl/curl.h>

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <string>
#include <utility>

namespace {

constexpr std::size_t MAX_FIRECRAWL_RESPONSE = 10 * 1024 * 1024;

struct ResponseBuffer {
    std::string body;
    bool too_large = false;
};

std::size_t write_response(char* data, std::size_t size, std::size_t count, void* context) {
    const std::size_t bytes = size * count;
    auto* buffer = static_cast<ResponseBuffer*>(context);
    if (buffer->body.size() + bytes > MAX_FIRECRAWL_RESPONSE) {
        buffer->too_large = true;
        return 0;
    }
    buffer->body.append(data, bytes);
    return bytes;
}

std::string trim_trailing_slashes(std::string value) {
    while (!value.empty() && value.back() == '/')
        value.pop_back();
    return value;
}

std::string firecrawl_url(const std::string& endpoint) {
    const char* configured = std::getenv("NUBOLS_FIRECRAWL_API_URL");
    std::string base = configured && *configured ? configured : "https://api.firecrawl.dev";
    base = trim_trailing_slashes(std::move(base));
    const bool includes_version = base.size() >= 3 && base.compare(base.size() - 3, 3, "/v2") == 0;
    return base + (includes_version ? "" : "/v2") + "/" + endpoint;
}

bool valid_base_url(const std::string& url) {
    return url.rfind("https://", 0) == 0 || url.rfind("http://", 0) == 0;
}

std::string response_error(const nebula::Json& payload) {
    if (!payload.is_object())
        return {};
    for (const char* key : {"error", "message", "error_description"}) {
        auto it = payload.find(key);
        if (it != payload.end() && it->is_string() && !it->get_ref<const std::string&>().empty())
            return it->get<std::string>();
    }
    return {};
}

} // namespace

FirecrawlResponse firecrawl_post(const std::string& endpoint, const nebula::Json& body) {
    FirecrawlResponse response;
    const std::string url = firecrawl_url(endpoint);
    if (!valid_base_url(url)) {
        response.error = "NUBOLS_FIRECRAWL_API_URL must use http:// or https://";
        return response;
    }

    CURL* curl = curl_easy_init();
    nebula::platform::configure_curl_tls(curl);
    if (!curl) {
        response.error = "Firecrawl request initialization failed";
        return response;
    }

    const std::string request_body = body.dump();
    ResponseBuffer buffer;
    char curl_error[CURL_ERROR_SIZE] = {};
    curl_slist* headers = nullptr;
    headers = curl_slist_append(headers, "Accept: application/json");
    headers = curl_slist_append(headers, "Content-Type: application/json");
    const std::string api_key = firecrawl_api_key();
    if (!api_key.empty()) {
        const std::string authorization = "Authorization: Bearer " + api_key;
        headers = curl_slist_append(headers, authorization.c_str());
    }

    curl_easy_setopt(curl, CURLOPT_URL, url.c_str());
    curl_easy_setopt(curl, CURLOPT_POST, 1L);
    curl_easy_setopt(curl, CURLOPT_POSTFIELDS, request_body.c_str());
    curl_easy_setopt(curl, CURLOPT_POSTFIELDSIZE, static_cast<long>(request_body.size()));
    curl_easy_setopt(curl, CURLOPT_HTTPHEADER, headers);
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, write_response);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, &buffer);
    curl_easy_setopt(curl, CURLOPT_ERRORBUFFER, curl_error);
    curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, 10L);
    curl_easy_setopt(curl, CURLOPT_TIMEOUT, 70L);
    curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);
    curl_easy_setopt(curl, CURLOPT_ACCEPT_ENCODING, "");
    curl_easy_setopt(curl, CURLOPT_USERAGENT, "nubols/0.1");
#if LIBCURL_VERSION_NUM >= 0x075500
    curl_easy_setopt(curl, CURLOPT_PROTOCOLS_STR, "http,https");
#else
    curl_easy_setopt(curl, CURLOPT_PROTOCOLS, CURLPROTO_HTTP | CURLPROTO_HTTPS);
#endif

    if (const auto* run = current_run_context(); run && run->stop_flag) {
        curl_easy_setopt(curl, CURLOPT_NOPROGRESS, 0L);
        curl_easy_setopt(curl, CURLOPT_XFERINFODATA, run->stop_flag);
        curl_easy_setopt(
            curl, CURLOPT_XFERINFOFUNCTION, +[](void* data, curl_off_t, curl_off_t, curl_off_t, curl_off_t) -> int {
                return static_cast<std::atomic<bool>*>(data)->load() ? 1 : 0;
            });
    }
    const CURLcode result = curl_easy_perform(curl);
    curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &response.status);
    curl_slist_free_all(headers);
    curl_easy_cleanup(curl);

    if (result != CURLE_OK) {
        response.error = buffer.too_large ? "Firecrawl response exceeded the 10 MiB limit"
                                          : (curl_error[0] ? curl_error : curl_easy_strerror(result));
        return response;
    }

    response.payload = nebula::Json::parse(buffer.body, nullptr, false);
    if (response.payload.is_discarded()) {
        response.payload = nebula::Json();
        response.error = "Firecrawl returned malformed JSON";
        return response;
    }

    if (response.status < 200 || response.status >= 300) {
        response.error = response_error(response.payload);
        if (response.error.empty())
            response.error = "Firecrawl returned HTTP " + std::to_string(response.status);
        // The keyless tier is rate limited; tell the agent how the user can fix it.
        const bool refused = response.status == 401 || response.status == 402 || response.status == 403 || response.status == 429;
        if (refused && api_key.empty())
            response.error += ". No Firecrawl API key is configured: ask the user to add one in the app's provider settings, or with "
                              "/auth firecrawl in the terminal app "
                              "(free key at firecrawl.dev), then retry.";
        return response;
    }
    const auto success = response.payload.find("success");
    if (success == response.payload.end() || !success->is_boolean() || !success->get<bool>()) {
        response.error = response_error(response.payload);
        if (response.error.empty())
            response.error = "Firecrawl reported a failed request";
        return response;
    }

    response.ok = true;
    return response;
}
