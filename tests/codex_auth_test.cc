#include "auth/codex_auth.hpp"
#include "httplib.h"
#include "remote/model_catalog.hpp"
#include "runtime/configuration/credential_store.hpp"
#include "runtime/paths.hpp"
#include <chrono>
#include <filesystem>
#include <fstream>
#include <thread>

#include <cstdlib>
#include <iostream>
#include <openssl/bn.h>
#include <openssl/core_names.h>
#include <openssl/evp.h>
#include <string>

namespace {

void require(bool condition, const std::string& message) {
    if (condition)
        return;
    std::cerr << "FAIL: " << message << "\n";
    std::exit(1);
}

std::string base64url(const std::string& input) {
    std::string encoded(4 * ((input.size() + 2) / 3) + 1, '\0');
    encoded.resize(EVP_EncodeBlock(reinterpret_cast<unsigned char*>(encoded.data()),
                                   reinterpret_cast<const unsigned char*>(input.data()), input.size()));
    for (char& ch : encoded) {
        if (ch == '+')
            ch = '-';
        if (ch == '/')
            ch = '_';
    }
    while (!encoded.empty() && encoded.back() == '=')
        encoded.pop_back();
    return encoded;
}

void test_chatgpt_id_token() {
    EVP_PKEY* key = EVP_PKEY_Q_keygen(nullptr, nullptr, "RSA", 2048);
    require(key != nullptr, "fixture RSA key");
    auto parameter = [&](const char* name) {
        BIGNUM* value = nullptr;
        require(EVP_PKEY_get_bn_param(key, name, &value) == 1, "fixture RSA parameter");
        std::string bytes(BN_num_bytes(value), '\0');
        BN_bn2bin(value, reinterpret_cast<unsigned char*>(bytes.data()));
        BN_free(value);
        return base64url(bytes);
    };
    const json jwks = {{"keys", json::array({{{"kty", "RSA"},
                                              {"kid", "fixture"},
                                              {"n", parameter(OSSL_PKEY_PARAM_RSA_N)},
                                              {"e", parameter(OSSL_PKEY_PARAM_RSA_E)}}})}};
    const json header = {{"alg", "RS256"}, {"kid", "fixture"}};
    const json payload = {{"iss", "https://auth.openai.com"},
                          {"aud", "fixture-client"},
                          {"sub", "fixture-subject"},
                          {"exp", 2000},
                          {"nonce", "fixture-nonce"}};
    const auto input = base64url(header.dump()) + "." + base64url(payload.dump());
    EVP_MD_CTX* digest = EVP_MD_CTX_new();
    require(digest && EVP_DigestSignInit(digest, nullptr, EVP_sha256(), nullptr, key) == 1, "fixture signing setup");
    size_t length = EVP_PKEY_size(key);
    std::string signature(length, '\0');
    require(EVP_DigestSign(digest, reinterpret_cast<unsigned char*>(signature.data()), &length,
                           reinterpret_cast<const unsigned char*>(input.data()), input.size()) == 1,
            "fixture signature");
    EVP_MD_CTX_free(digest);
    EVP_PKEY_free(key);
    signature.resize(length);
    const auto token = input + "." + base64url(signature);
    require(chatgpt_verify_id_token(token, "fixture-client", "fixture-nonce", jwks, 1000) == "fixture-subject", "valid JWT");
    require(chatgpt_verify_id_token(token, "fixture-client", "wrong", jwks, 1000).empty(), "nonce mismatch");
    require(chatgpt_verify_id_token(token, "wrong", "fixture-nonce", jwks, 1000).empty(), "audience mismatch");
    require(chatgpt_verify_id_token(token, "fixture-client", "fixture-nonce", jwks, 2000).empty(), "expired JWT");
    signature.front() ^= 1;
    require(chatgpt_verify_id_token(input + "." + base64url(signature), "fixture-client", "fixture-nonce", jwks, 1000).empty(),
            "tampered JWT");
}

} // namespace

int main() {
    test_chatgpt_id_token();
    const json catalog = {
        {"models", json::array({{{"slug", "gpt-visible"},
                                 {"display_name", "GPT Visible"},
                                 {"description", "Visible model"},
                                 {"visibility", "list"},
                                 {"context_window", 128000}},
                                {{"slug", "gpt-6.3-astra"}, {"display_name", "GPT-6.3-Astra"}, {"visibility", "list"}},
                                {{"slug", "gpt-hidden"}, {"display_name", "GPT Hidden"}, {"visibility", "hide"}},
                                {{"slug", "gpt-object-fields"},
                                 {"visibility", "list"},
                                 {"display_name", json::object()},
                                 {"description", json::object()}}})}};

    const auto models = chatgpt_parse_models(catalog);
    require(model_context_window("openai-chatgpt", "gpt-visible") == 128000, "provider context window is retained");
    require(models.size() == 3, "hidden models are excluded from the picker");
    require(models[0].slug == "gpt-visible" && models[0].display_name == "GPT Visible" && models[0].description == "Visible model",
            "ChatGPT model fields are preserved");
    require(models[1].display_name == "GPT-6.3 Astra", "model names are written as OpenAI does");
    require(models[2].slug == "gpt-object-fields" && models[2].display_name.empty() && models[2].description.empty(),
            "non-string display details are ignored");
    require(chatgpt_parse_models(json{{"models", json::object()}}).empty(), "unexpected catalog shapes return an empty list");

    char pattern[] = "/tmp/nubols-codex-storage-XXXXXX";
    require(mkdtemp(pattern) != nullptr, "isolated credential directory");
    const std::filesystem::path root = pattern;
    setenv("HOME", pattern, 1);
    nebula::runtime::configure_paths({root.string(), (root / ".nubols").string()});
    std::filesystem::create_directories(root / ".codex");
    std::ofstream(root / ".codex/auth.json") << R"({"tokens":{"access_token":"import-fixture","account_id":"account-fixture"}})";
    require(chatgpt_access_token().empty(), "unrelated CLI credentials are not imported automatically");
    require(!chatgpt_has_credentials(), "CLI login does not imply a Nubols connection");
    const auto token = root / ".nubols/oauth/chatgpt-plan.json";
    require(!std::filesystem::exists(token), "credential lookup does not persist a connection");
    {
        nebula::runtime::CredentialTransaction transaction(token.string());
        transaction.save({{"access_token", "new-fixture"},
                          {"refresh_token", "refresh-fixture"},
                          {"client_id", "test-client"},
                          {"scope", "chatgpt.tokens.use.direct"},
                          {"expires_at", 4000000000L}});
    }
    require(chatgpt_access_token() == "new-fixture", "fresh stored token is read");
    require(chatgpt_has_credentials(), "stored plan tokens count as a connection");
    std::filesystem::copy_file(token, token.string() + ".keep");
    require(chatgpt_sign_out() && !std::filesystem::exists(token) && !chatgpt_has_credentials(),
            "sign-out removes the stored plan tokens");
    std::filesystem::rename(token.string() + ".keep", token);
    std::filesystem::copy_file(token, token.string() + ".bak");
    std::ofstream(token) << "{broken";
    std::string credential_error;
    require(chatgpt_access_token(&credential_error).empty() && !credential_error.empty(),
            "invalid storage returns a credential error instead of resurrecting backup");
    require(!chatgpt_has_credentials(), "invalid storage is not reported as authorized");
    nebula::runtime::CredentialTransaction(token.string()).clear();
    const auto flow = chatgpt_browser_login_start();
    require(!flow.flow_id.empty() && flow.authorization_url.rfind("https://auth.openai.com/api/accounts/authorize?", 0) == 0,
            "browser sign-in starts before the user returns");
    require(chatgpt_browser_login_status(flow.flow_id).status == "pending", "browser sign-in is pending");
    httplib::Params auth_params;
    httplib::detail::parse_query_text(flow.authorization_url.substr(flow.authorization_url.find('?') + 1), auth_params);
    const auto callback = auth_params.find("redirect_uri")->second;
    const auto state = auth_params.find("state")->second;
    for (const auto& invalid :
         {std::string("https://attacker.invalid/auth/callback?state=") + state + "&code=fixture",
          callback + "?state=wrong&code=fixture", callback + "?state=" + state + "&state=" + state + "&code=fixture",
          callback + "?state=" + state + "&code=", callback + "?state=" + state + "&code=fixture#fragment",
          callback + "?state=" + state + "&code=fixture\r\n"})
        require(!chatgpt_browser_login_callback(flow.flow_id, invalid).ok, "invalid remote callback rejected");
    require(!chatgpt_browser_login_callback("different-flow", callback + "?state=" + state + "&error=access_denied").ok,
            "callback is bound to its flow");
    require(chatgpt_browser_login_status(flow.flow_id).status == "pending", "invalid callbacks do not consume sign-in");
    require(chatgpt_browser_login_callback(flow.flow_id, callback + "?state=" + state + "&error=access_denied").ok,
            "matching remote callback accepted without fetching its URL");
    for (int attempt = 0; attempt < 100 && chatgpt_browser_login_status(flow.flow_id).status == "pending"; ++attempt)
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    require(chatgpt_browser_login_status(flow.flow_id).status == "error", "provider refusal finishes remote flow");
    require(!chatgpt_browser_login_callback(flow.flow_id, callback + "?state=" + state + "&code=replayed").ok,
            "completed callback cannot be replayed");
    const auto cancelled_flow = chatgpt_browser_login_start();
    chatgpt_browser_login_cancel(cancelled_flow.flow_id);
    for (int attempt = 0; attempt < 100 && chatgpt_browser_login_status(cancelled_flow.flow_id).status == "pending"; ++attempt)
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    require(chatgpt_browser_login_status(cancelled_flow.flow_id).message == "ChatGPT sign-in cancelled.",
            "closing the browser and cancelling releases the callback listener");
    std::filesystem::remove_all(root);

    std::cout << "PASS: ChatGPT authentication and model catalog\n";
    return 0;
}
