#include "firecrawl_test_server.hpp"
#include "remote/model_catalog.hpp"
#include "remote/model_registry.hpp"

#include "util/json.hpp"

#include <filesystem>
#include <fstream>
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
    char scratch[] = "/tmp/nubols-model-registry-test-XXXXXX";
    require(mkdtemp(scratch) != nullptr, "temporary cache directory");
    const std::string cache = std::string(scratch) + "/cache";
    configure_model_registry(cache);

    // The compiled-in models.dev snapshot covers every routed provider.
    require(model_context_window("opencode-go", "opencode-go/deepseek-v4-pro") == 1000000,
            "registry supplies context before discovery");
    require(model_context_window("opencode-go", "deepseek-v4-pro") == 1000000,
            "bare and qualified IDs resolve the same context window");
    require(model_context_window("claude-agent", "claude-haiku-5-5") == 1000000, "Claude Code models use Anthropic limits");
    require(model_context_window("claude-agent", "claude-fable-5-2[1m]") == 1000000, "selector options are ignored");
    require(model_context_window("google-vertex", "google/gemini-3.5-flash") > 0, "publisher prefixes are ignored");
    require(model_context_window("openai-chatgpt", "gpt-5.2") > 0, "ChatGPT plan models use OpenAI limits");
    require(model_context_window("local", "claude-haiku-5-5") == 0, "unknown providers are not guessed");
    require(model_context_window("opencode-go", "unknown-model") == 0, "unknown models keep the explicit fallback");
    require(model_registry_source().rfind("bundled ", 0) == 0, "bundled snapshot is the first source");

    // Provider-reported windows win and persist across restarts.
    record_model_context_window("opencode-go", "deepseek-v4-pro", 200000);
    require(model_context_window("opencode-go", "opencode-go/deepseek-v4-pro") == 200000,
            "provider metadata overrides registry limits");
    configure_model_registry(cache);
    require(remembered_context_window("opencode-go", "deepseek-v4-pro") == 200000, "reported windows are remembered");

    // A downloaded catalog is trimmed to routed providers and token limits.
    const auto trimmed = nebula::Json::parse(trim_model_catalog(
        R"({"anthropic":{"models":{"claude-x":{"limit":{"context":5000,"output":100},"cost":{"input":1}},
             "claude-y":{"limit":{"context":9000},"cost":{"input":2,"output":4,"cache_write":2.5,"audio":9,
               "tiers":[{"input":3,"output":6,"tier":{"type":"context","size":100}}]}},
             "no-limit":{"name":"n"}}},"unrelated":{"models":{"m":{"limit":{"context":1}}}}})",
        "2099-01-01"));
    require(trimmed["updated"] == "2099-01-01" && trimmed["providers"].size() == 1 &&
                trimmed["providers"]["anthropic"]["claude-x"] == nebula::Json({{"context", 5000}, {"output", 100}}),
            "trimming keeps routed providers and limits, dropping incomplete prices");
    require(trimmed["providers"]["anthropic"]["claude-y"]["cost"] ==
                nebula::Json::parse(R"({"input":2,"output":4,"cache_write":2.5,"tiers":[{"above":100,"input":3,"output":6}]})"),
            "trimming keeps prices and context tiers");
    // It is read as it arrives, so braces and quotes inside texts must not confuse it.
    const auto tricky = nebula::Json::parse(trim_model_catalog(
        R"({"openai":{"id":"openai","note":"a } \"models\": { \\","env":[{"models":{"fake":{"limit":{"context":1}}}}],
             "models":{"a\/b":{"name":"{[\"","limit":{"context":7}},"skip":3}},"anthropic":null})",
        "2099-01-01"));
    require(tricky["providers"].size() == 1 && tricky["providers"]["openai"].size() == 1 &&
                tricky["providers"]["openai"].begin().value()["context"] == 7,
            "only the provider's own models are read");
    for (const char* damaged :
         {R"({"openai":{"models":{"m":{"limit":{"context":7}}}})", R"({"openai":{"models":{"m":{"limit":{"context":}}}}})",
          R"([{"openai":{"models":{"m":{"limit":{"context":7}}}}}])", ""})
        require(nebula::Json::parse(trim_model_catalog(damaged, "2099-01-01"))["providers"].empty(), "a damaged catalog is not used");
    { std::ofstream(cache + "/models.json") << trimmed.dump(); }
    configure_model_registry(cache);
    require(model_registry_source() == "downloaded 2099-01-01" && model_context_window("claude-agent", "claude-x") == 5000,
            "a newer downloaded catalog replaces the snapshot");
    const auto prices = registry_model_prices("claude-agent", "claude-y");
    require(prices["input_per_million"] == 2 && prices["cache_write_5m_per_million"] == 2.5 &&
                prices["cache_write_1h_per_million"] == 4 && prices["context_tiers"][0]["above_input_tokens"] == 100 &&
                prices["source"] == "models.dev downloaded 2099-01-01",
            "catalog prices map onto pricing snapshot fields");
    require(registry_model_prices("claude-agent", "claude-x").empty(), "models without prices stay unpriced");
    // Refresh downloads with the saved ETag and installs atomically.
    std::filesystem::remove(cache + "/models.json");
    std::filesystem::remove(cache + "/models.meta.json");
    configure_model_registry(cache);
    {
        FirecrawlTestServer catalog(R"({"openai":{"models":{"gpt-test":{"limit":{"context":7000}}}}})", "200 OK", "ETag: \"v1\"\r\n");
        std::string error;
        require(refresh_model_registry(catalog.base_url() + "/api.json", false, &error), "refresh succeeds: " + error);
        require(model_context_window("openai", "gpt-test") == 7000, "refreshed limits apply immediately");
        require(model_registry_source().rfind("downloaded ", 0) == 0, "refreshed catalog is the source");
        require(std::filesystem::exists(cache + "/models.json"), "refreshed catalog is cached");
    }
    {
        FirecrawlTestServer unchanged("", "304 Not Modified");
        require(refresh_model_registry(unchanged.base_url() + "/api.json", false), "a recent check is not repeated");
        require(unchanged.request().method.empty(), "no request within a day of the last check");
        require(refresh_model_registry(unchanged.base_url() + "/api.json", true), "a forced check accepts 304");
        require(unchanged.request().headers.find("If-None-Match: \"v1\"") != std::string::npos, "ETag is sent");
        require(model_context_window("openai", "gpt-test") == 7000, "304 keeps the cached catalog");
    }
    {
        FirecrawlTestServer broken("not json");
        require(!refresh_model_registry(broken.base_url() + "/api.json", true), "an unusable catalog is rejected");
        require(model_context_window("openai", "gpt-test") == 7000, "a failed refresh keeps the previous catalog");
    }
    std::filesystem::remove_all(scratch);
    configure_model_registry("");
    const auto& models = built_in_runtime_models();
    require(models.empty(), "runtime models come from provider discovery");
    for (const auto* id : {"openai-chatgpt", "opencode-go", "azure", "google-vertex", "amazon-bedrock"})
        require(find_provider(id).has_value(), std::string("registered provider: ") + id);
    setenv("AZURE_RESOURCE_NAME", "example", 1);
    setenv("GOOGLE_VERTEX_PROJECT", "sandbox-project", 1);
    setenv("GOOGLE_VERTEX_LOCATION", "global", 1);
    setenv("AWS_REGION", "us-west-2", 1);
    require(resolve_runtime_model("openai-chatgpt/account-model").url == "https://api.openai.com/v1/responses",
            "ChatGPT plan uses the public Responses endpoint");
    require(resolve_runtime_model("azure/deployment").url == "https://example.openai.azure.com/openai/v1/responses",
            "Azure routes to its configured resource");
    require(resolve_runtime_model("google-vertex/google/gemini").url ==
                "https://aiplatform.googleapis.com/v1/projects/sandbox-project/locations/global/endpoints/openapi/chat/completions",
            "Vertex routes to its configured project");
    require(resolve_runtime_model("amazon-bedrock/catalog-model").url ==
                "https://bedrock-mantle.us-west-2.api.aws/v1/chat/completions",
            "Bedrock routes to its configured region");
    setenv("AZURE_RESOURCE_NAME", "invalid/example", 1);
    const auto invalid_azure = resolve_runtime_model("azure/deployment");
    require(invalid_azure.provider == "azure" && invalid_azure.url.empty(), "invalid Azure resource never falls back to Codex");
    require(!find_built_in_runtime_model("missing").has_value(), "unknown models are not treated as built-in models");

    const auto responses = find_runtime_model("opencode-go/gpt-5.6-luna");
    require(responses && responses->protocol == ProviderProtocol::OpenAIResponses,
            "OpenCode Go Responses models retain their route protocol");
    const auto grok = find_runtime_model("opencode-go/grok-4.5");
    require(grok && grok->protocol == ProviderProtocol::OpenAIResponses, "OpenCode Go Grok models use the Responses endpoint family");
    const auto muse = find_runtime_model("opencode-go/muse-spark-1.2-contributor");
    require(muse && muse->protocol == ProviderProtocol::OpenAIResponses, "OpenCode Go Muse models use the Responses endpoint family");
    const auto messages = find_runtime_model("opencode-go/minimax-m3");
    require(messages && messages->protocol == ProviderProtocol::AnthropicMessages,
            "OpenCode Go Messages models retain their route protocol");
    const auto opencode = find_provider("opencode-go");
    require(opencode && opencode->auth_type == ProviderAuthType::Bearer, "OpenCode Go is a bearer-auth provider pack");
    const auto kimi = find_runtime_model("opencode-go/kimi-k3");
    require(kimi && kimi->protocol == ProviderProtocol::OpenAIChatCompletions,
            "OpenCode Go openai-compatible models use Chat Completions");

    const auto codex = resolve_runtime_model("gpt-5.4");
    require(codex.provider == "openai-chatgpt", "unprefixed ChatGPT models route through ChatGPT plan");
    require(codex.url == "https://api.openai.com/v1/responses", "dynamic ChatGPT models use the public endpoint");

    const auto opencode_flash = resolve_runtime_model("opencode-go/deepseek-v4-flash");
    require(opencode_flash.provider == "opencode-go", "OpenCode Go selection routes through OpenCode Go, not Codex");
    require(opencode_flash.url.find("opencode.ai") != std::string::npos,
            "OpenCode Go selection uses the OpenCode Go gateway endpoint");

    const auto opencode_luna = resolve_runtime_model("opencode-go/gpt-5.6-luna");
    require(opencode_luna.provider == "opencode-go" && opencode_luna.protocol == ProviderProtocol::OpenAIResponses,
            "OpenCode Go catalog ChatGPT models stay on the OpenCode Go route");

    const auto flash_efforts = reasoning_efforts_for("deepseek-v4-flash");
    require(flash_efforts == std::vector<std::string>({"low", "high", "max"}),
            "deepseek-v4-flash carries its verbatim OpenCode Go efforts");
    const auto saved_codex = resolve_runtime_model("codex/gpt-5.4");
    require(saved_codex.provider == "openai-chatgpt" && saved_codex.slug == "openai-chatgpt/gpt-5.4",
            "saved Codex model identifiers resolve to ChatGPT plan");
    const auto codex_56_efforts = reasoning_efforts_for("gpt-5.6-luna");
    require(codex_56_efforts == std::vector<std::string>({"none", "low", "medium", "high", "xhigh", "max"}),
            "Codex 5.6 models carry the full effort set");
    const auto fallback_efforts = reasoning_efforts_for("glm-5");
    require(fallback_efforts == std::vector<std::string>({"low", "medium", "high", "xhigh"}),
            "unknown models keep the default effort levels");
    require(resolve_runtime_model("opencode-go/deepseek-v4-flash").reasoning_efforts == flash_efforts,
            "resolved OpenCode Go routes expose their model efforts");
    require(valid_reasoning_effort("none") && valid_reasoning_effort("minimal") && valid_reasoning_effort("max") &&
                !valid_reasoning_effort("turbo"),
            "reasoning effort validation accepts the verbatim token set");

    std::cout << "PASS: built-in runtime model catalog\n";
    return 0;
}
