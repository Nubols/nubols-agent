#include "tools/web_fetch.hpp"

#include "tools/firecrawl.hpp"
#include "tools/registry.hpp"

#include <string>
#include <utility>

namespace {

bool valid_web_url(const std::string& url) {
    return url.rfind("https://", 0) == 0 || url.rfind("http://", 0) == 0;
}

std::string truncate_utf8(std::string text, bool& truncated) {
    truncated = text.size() > MAX_TOOL_OUTPUT;
    if (!truncated)
        return text;
    std::size_t end = MAX_TOOL_OUTPUT;
    while (end > 0 && (static_cast<unsigned char>(text[end]) & 0xc0) == 0x80)
        --end;
    text.resize(end);
    return text;
}

std::string metadata_string(const nebula::Json& metadata, const char* key) {
    auto value = metadata.find(key);
    return value != metadata.end() && value->is_string() ? value->get<std::string>() : std::string();
}

} // namespace

nebula::Json web_fetch(const std::string& url) {
    if (!valid_web_url(url))
        return {{"ok", false}, {"backend", "firecrawl"}, {"error", "web_fetch only supports http:// and https:// URLs"}};

    const FirecrawlResponse response =
        firecrawl_post("scrape", {{"url", url}, {"formats", nebula::Json::array({"markdown"})}, {"onlyMainContent", true}});
    if (!response.ok) {
        return {{"ok", false}, {"backend", "firecrawl"}, {"url", url}, {"status", response.status}, {"error", response.error}};
    }

    auto data_it = response.payload.find("data");
    if (data_it == response.payload.end() || !data_it->is_object())
        return {{"ok", false},
                {"backend", "firecrawl"},
                {"url", url},
                {"status", response.status},
                {"error", "Firecrawl scrape response is missing data"}};

    const nebula::Json& data = *data_it;
    const auto markdown_it = data.find("markdown");
    const std::string markdown =
        markdown_it != data.end() && markdown_it->is_string() ? markdown_it->get<std::string>() : std::string();
    if (markdown.empty())
        return {{"ok", false},
                {"backend", "firecrawl"},
                {"url", url},
                {"status", response.status},
                {"error", "Firecrawl scrape returned no Markdown"}};

    const auto metadata_it = data.find("metadata");
    const nebula::Json metadata = metadata_it != data.end() && metadata_it->is_object() ? *metadata_it : nebula::Json::object();
    std::string final_url = metadata_string(metadata, "url");
    if (final_url.empty())
        final_url = metadata_string(metadata, "sourceURL");
    if (final_url.empty())
        final_url = url;
    long target_status = response.status;
    if (auto status = metadata.find("statusCode"); status != metadata.end() && status->is_number_integer())
        target_status = status->get<long>();

    bool truncated = false;
    nebula::Json output = {{"ok", true},
                           {"url", std::move(final_url)},
                           {"status", target_status},
                           {"backend", "firecrawl"},
                           {"format", "markdown"},
                           {"text", truncate_utf8(markdown, truncated)}};
    const std::string title = metadata_string(metadata, "title");
    const std::string content_type = metadata_string(metadata, "contentType");
    if (!title.empty())
        output["title"] = title;
    if (!content_type.empty())
        output["content_type"] = content_type;
    if (truncated)
        output["truncated"] = true;
    if (response.payload.contains("id"))
        output["request_id"] = response.payload["id"];
    if (response.payload.contains("creditsUsed"))
        output["credits_used"] = response.payload["creditsUsed"];
    return output;
}

nebula::Json handle_web_fetch(const nebula::Json& args) {
    if (!args.contains("url") || !args["url"].is_string() || args["url"].get_ref<const std::string&>().empty())
        return {{"ok", false}, {"backend", "firecrawl"}, {"error", "url must be a non-empty string"}};
    return web_fetch(args["url"].get<std::string>());
}

void register_web_fetch_tool() {
    register_tool({"web_fetch",
                   "Scrape an HTTP(S) page through Firecrawl and return clean Markdown.",
                   {{"type", "object"}, {"properties", {{"url", {{"type", "string"}}}}}, {"required", {"url"}}},
                   handle_web_fetch});
}
