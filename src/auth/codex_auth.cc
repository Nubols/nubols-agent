#include "auth/codex_auth.hpp"
#include "remote/model_catalog.hpp"
#include "runtime/configuration/credential_store.hpp"
#include "runtime/usage/plan_limits.hpp"
#include "session/session.hpp"

#include "httplib.h"
#include "runtime/execution/background_events.hpp"

#include <memory>
#include <openssl/bn.h>
#include <openssl/core_names.h>
#include <openssl/evp.h>
#include <openssl/param_build.h>
#include <openssl/rand.h>
#include <openssl/sha.h>

#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <condition_variable>
#include <cstdlib>
#include <curl/curl.h>
#include <filesystem>
#include <functional>
#include <iomanip>
#include <iostream>
#include <mutex>
#include <sstream>
#include <sys/stat.h>
#include <thread>

namespace fs = std::filesystem;

namespace {

struct HttpResponse {
    long status = 0;
    std::string body;
};

std::string oauth_dir() {
    std::string dir = nebula_dir() + "/oauth";
    fs::create_directories(dir);
    return dir;
}

long now_unix() {
    return static_cast<long>(std::chrono::system_clock::to_time_t(std::chrono::system_clock::now()));
}

size_t write_cb(char* ptr, size_t size, size_t nmemb, void* userdata) {
    auto* out = static_cast<std::string*>(userdata);
    out->append(ptr, size * nmemb);
    return size * nmemb;
}

std::string url_encode(const std::string& value) {
    std::ostringstream out;
    out << std::hex << std::uppercase;
    for (unsigned char c : value) {
        if (std::isalnum(c) || c == '-' || c == '_' || c == '.' || c == '~') {
            out << c;
        } else {
            out << '%' << std::setw(2) << std::setfill('0') << static_cast<int>(c);
        }
    }
    return out.str();
}

std::string form_encode(const std::vector<std::pair<std::string, std::string>>& fields) {
    std::string out;
    for (auto& [k, v] : fields) {
        if (!out.empty())
            out += "&";
        out += url_encode(k) + "=" + url_encode(v);
    }
    return out;
}

HttpResponse http_post_form(const std::string& url, const std::vector<std::pair<std::string, std::string>>& fields) {
    HttpResponse resp;
    CURL* curl = curl_easy_init();
    if (!curl) {
        resp.body = "curl init failed";
        return resp;
    }

    std::string body = form_encode(fields);
    struct curl_slist* headers = nullptr;
    headers = curl_slist_append(headers, "Content-Type: application/x-www-form-urlencoded");

    curl_easy_setopt(curl, CURLOPT_URL, url.c_str());
    curl_easy_setopt(curl, CURLOPT_POSTFIELDS, body.c_str());
    curl_easy_setopt(curl, CURLOPT_HTTPHEADER, headers);
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, write_cb);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, &resp.body);
    curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);
    curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, 5L);
    curl_easy_setopt(curl, CURLOPT_TIMEOUT, 12L);

    CURLcode rc = curl_easy_perform(curl);
    if (rc != CURLE_OK)
        resp.body = curl_easy_strerror(rc);
    curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &resp.status);
    curl_slist_free_all(headers);
    curl_easy_cleanup(curl);
    return resp;
}

HttpResponse http_get_json(const std::string& url, const std::string& bearer) {
    HttpResponse resp;
    CURL* curl = curl_easy_init();
    if (!curl) {
        resp.body = "curl init failed";
        return resp;
    }

    struct curl_slist* headers = nullptr;
    headers = curl_slist_append(headers, "Accept: application/json");
    headers = curl_slist_append(headers, "User-Agent: nubols/0.1");
    if (!bearer.empty())
        headers = curl_slist_append(headers, ("Authorization: Bearer " + bearer).c_str());
    curl_easy_setopt(curl, CURLOPT_URL, url.c_str());
    curl_easy_setopt(curl, CURLOPT_HTTPHEADER, headers);
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, write_cb);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, &resp.body);
    curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);
    curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, 5L);
    curl_easy_setopt(curl, CURLOPT_TIMEOUT, 12L);

    CURLcode rc = curl_easy_perform(curl);
    if (rc != CURLE_OK)
        resp.body = curl_easy_strerror(rc);
    curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &resp.status);
    curl_slist_free_all(headers);
    curl_easy_cleanup(curl);
    return resp;
}

std::string base64_url(const unsigned char* data, size_t len) {
    const char* table = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_";
    std::string out;
    for (size_t i = 0; i < len; i += 3) {
        unsigned int v = data[i] << 16;
        if (i + 1 < len)
            v |= data[i + 1] << 8;
        if (i + 2 < len)
            v |= data[i + 2];
        out.push_back(table[(v >> 18) & 63]);
        out.push_back(table[(v >> 12) & 63]);
        if (i + 1 < len)
            out.push_back(table[(v >> 6) & 63]);
        if (i + 2 < len)
            out.push_back(table[v & 63]);
    }
    return out;
}

std::vector<unsigned char> base64_url_decode(std::string s) {
    for (char& c : s) {
        if (c == '-')
            c = '+';
        else if (c == '_')
            c = '/';
    }
    while (s.size() % 4)
        s.push_back('=');

    std::vector<unsigned char> out((s.size() * 3) / 4 + 3);
    int n = EVP_DecodeBlock(out.data(), reinterpret_cast<const unsigned char*>(s.data()), static_cast<int>(s.size()));
    if (n < 0)
        return {};
    while (!s.empty() && s.back() == '=') {
        --n;
        s.pop_back();
    }
    out.resize(static_cast<size_t>(std::max(0, n)));
    return out;
}

std::string random_urlsafe(size_t bytes) {
    std::vector<unsigned char> buf(bytes);
    if (RAND_bytes(buf.data(), static_cast<int>(buf.size())) != 1)
        throw std::runtime_error("Could not generate an OAuth secret.");
    return base64_url(buf.data(), buf.size());
}

std::string pkce_challenge(const std::string& verifier) {
    unsigned char digest[SHA256_DIGEST_LENGTH];
    SHA256(reinterpret_cast<const unsigned char*>(verifier.data()), verifier.size(), digest);
    return base64_url(digest, sizeof(digest));
}

constexpr auto kChatGptResource = "https://api.openai.com/v1";
constexpr auto kChatGptIssuer = "https://auth.openai.com";
constexpr auto kChatGptToken = "https://auth.openai.com/api/accounts/oauth/token";
constexpr auto kChatGptScope = "chatgpt.tokens.use.direct";

std::string chatgpt_token_path() {
    return oauth_dir() + "/chatgpt-plan.json";
}

std::string string_field(const json& doc, const char* key) {
    const auto it = doc.find(key);
    return it != doc.end() && it->is_string() ? it->get<std::string>() : std::string{};
}

bool plan_scope(const json& document) {
    std::istringstream scopes(string_field(document, "scope"));
    std::string scope;
    while (scopes >> scope)
        if (scope == kChatGptScope)
            return true;
    return false;
}

std::string host_id() {
    nebula::runtime::CredentialTransaction file(oauth_dir() + "/chatgpt-host.json");
    const auto previous = string_field(file.read(), "id");
    if (!previous.empty())
        return previous;
    unsigned char bytes[16];
    if (RAND_bytes(bytes, sizeof(bytes)) != 1)
        throw std::runtime_error("Could not generate the ChatGPT host identity.");
    bytes[6] = (bytes[6] & 0x0f) | 0x40;
    bytes[8] = (bytes[8] & 0x3f) | 0x80;
    std::ostringstream value;
    value << "urn:uuid:" << std::hex << std::setfill('0');
    for (size_t i = 0; i < sizeof(bytes); ++i) {
        if (i == 4 || i == 6 || i == 8 || i == 10)
            value << '-';
        value << std::setw(2) << static_cast<int>(bytes[i]);
    }
    file.save({{"id", value.str()}});
    return value.str();
}

json decode_jwt_part(const std::string& part) {
    const auto decoded = base64_url_decode(part);
    return json::parse(decoded.begin(), decoded.end(), nullptr, false);
}

bool verify_rs256(const json& key, const std::string& input, const std::vector<unsigned char>& signature) {
    const auto modulus = base64_url_decode(string_field(key, "n"));
    const auto exponent = base64_url_decode(string_field(key, "e"));
    if (modulus.size() < 256 || modulus.size() > 1024 || exponent.empty() || exponent.size() > 8 || signature.size() != modulus.size())
        return false;
    const std::unique_ptr<BIGNUM, decltype(&BN_free)> n(BN_bin2bn(modulus.data(), modulus.size(), nullptr), BN_free);
    const std::unique_ptr<BIGNUM, decltype(&BN_free)> e(BN_bin2bn(exponent.data(), exponent.size(), nullptr), BN_free);
    const std::unique_ptr<OSSL_PARAM_BLD, decltype(&OSSL_PARAM_BLD_free)> builder(OSSL_PARAM_BLD_new(), OSSL_PARAM_BLD_free);
    if (!n || !e || !builder || OSSL_PARAM_BLD_push_BN(builder.get(), OSSL_PKEY_PARAM_RSA_N, n.get()) != 1 ||
        OSSL_PARAM_BLD_push_BN(builder.get(), OSSL_PKEY_PARAM_RSA_E, e.get()) != 1)
        return false;
    const std::unique_ptr<OSSL_PARAM, decltype(&OSSL_PARAM_free)> params(OSSL_PARAM_BLD_to_param(builder.get()), OSSL_PARAM_free);
    const std::unique_ptr<EVP_PKEY_CTX, decltype(&EVP_PKEY_CTX_free)> context(EVP_PKEY_CTX_new_from_name(nullptr, "RSA", nullptr),
                                                                              EVP_PKEY_CTX_free);
    EVP_PKEY* raw_key = nullptr;
    if (!params || !context || EVP_PKEY_fromdata_init(context.get()) != 1 ||
        EVP_PKEY_fromdata(context.get(), &raw_key, EVP_PKEY_PUBLIC_KEY, params.get()) != 1)
        return false;
    const std::unique_ptr<EVP_PKEY, decltype(&EVP_PKEY_free)> public_key(raw_key, EVP_PKEY_free);
    const std::unique_ptr<EVP_MD_CTX, decltype(&EVP_MD_CTX_free)> digest(EVP_MD_CTX_new(), EVP_MD_CTX_free);
    return digest && EVP_DigestVerifyInit(digest.get(), nullptr, EVP_sha256(), nullptr, public_key.get()) == 1 &&
           EVP_DigestVerify(digest.get(), signature.data(), signature.size(), reinterpret_cast<const unsigned char*>(input.data()),
                            input.size()) == 1;
}

} // namespace

std::string chatgpt_verify_id_token(const std::string& token, const std::string& client, const std::string& nonce, const json& keys,
                                    long now) {
    const auto a = token.find('.');
    if (token.size() > 65536 || a == std::string::npos)
        return {};
    const auto b = token.find('.', a + 1);
    if (b == std::string::npos || token.find('.', b + 1) != std::string::npos)
        return {};
    const auto header = decode_jwt_part(token.substr(0, a));
    const auto payload = decode_jwt_part(token.substr(a + 1, b - a - 1));
    if (!header.is_object() || !payload.is_object() || string_field(header, "alg") != "RS256" ||
        string_field(payload, "iss") != kChatGptIssuer || string_field(payload, "nonce") != nonce || !payload.contains("exp") ||
        !payload["exp"].is_number_integer() || payload["exp"].get<long>() <= now)
        return {};
    const auto aud = payload.value("aud", json{});
    if (aud != client && (!aud.is_array() || std::find(aud.begin(), aud.end(), client) == aud.end() ||
                          (aud.size() > 1 && string_field(payload, "azp") != client)))
        return {};
    const auto sub = string_field(payload, "sub");
    const auto kid = string_field(header, "kid");
    if (sub.empty() || kid.empty())
        return {};
    if (!keys.is_object() || !keys.contains("keys") || !keys["keys"].is_array())
        return {};
    const auto signature = base64_url_decode(token.substr(b + 1));
    for (const auto& key : keys["keys"])
        if (key.is_object() && string_field(key, "kid") == kid && string_field(key, "kty") == "RSA" &&
            verify_rs256(key, token.substr(0, b), signature))
            return sub;
    return {};
}

namespace {
bool apply_chatgpt_tokens(json& doc, const json& payload) {
    if (!payload.is_object() || string_field(payload, "access_token").empty() || string_field(payload, "refresh_token").empty() ||
        !payload.contains("expires_in") || !payload["expires_in"].is_number_integer())
        return false;
    const auto expiry = payload["expires_in"].get<long>();
    if (expiry <= 0 || expiry > 86400L * 30)
        return false;
    for (const auto* key : {"access_token", "refresh_token", "scope"})
        if (payload.contains(key))
            doc[key] = payload[key];
    doc["expires_at"] = now_unix() + expiry;
    return true;
}
} // namespace

namespace {
struct LoginCancellation {
    std::mutex mutex;
    std::condition_variable changed;
    std::atomic<bool> requested{false};
    std::string callback_url;
    std::string state;
    std::string code;
    std::string client;
    bool received = false;

    void request() {
        const std::lock_guard lock(mutex);
        requested = true;
        changed.notify_one();
    }
};

CodexAuthResult run_chatgpt_login(const std::function<void(const std::string&)>& show_url, LoginCancellation& stop) {
    try {
        const auto state = random_urlsafe(32);
        const auto nonce = random_urlsafe(32);
        const auto verifier = random_urlsafe(48);
        const auto previous = nebula::runtime::CredentialTransaction(chatgpt_token_path()).read();
        const auto existing_client = string_field(previous, "client_id");
        const auto host = host_id();
        std::string code, client;
        httplib::Server server;
        server.Get("/auth/callback", [&](const httplib::Request& req, httplib::Response& res) {
            res.set_header("Cache-Control", "no-store");
            std::lock_guard lock(stop.mutex);
            if (req.get_param_value("state") != state || stop.requested || stop.received) {
                res.status = 400;
                res.set_content("Sign-in state mismatch.", "text/plain");
                return;
            }
            if (!stop.received) {
                stop.received = true;
                if (!req.has_param("error")) {
                    stop.code = req.get_param_value("code");
                    stop.client = req.get_param_value("client_id");
                }
            }
            res.set_content("Return to Nubols to see the sign-in result.", "text/plain");
            stop.changed.notify_one();
        });
        const auto port = server.bind_to_any_port("127.0.0.1");
        if (port <= 0)
            return {false, "Could not start the ChatGPT callback listener."};
        const auto redirect = "http://127.0.0.1:" + std::to_string(port) + "/auth/callback";
        {
            const std::lock_guard lock(stop.mutex);
            stop.callback_url = redirect;
            stop.state = state;
            stop.code.clear();
            stop.client.clear();
            stop.received = false;
        }
        std::vector<std::pair<std::string, std::string>> fields = {
            {"client_id", existing_client.empty() ? "dynamic_agent_client" : existing_client},
            {"ext_agent_host_id", host},
            {"response_type", "code"},
            {"redirect_uri", redirect},
            {"resource", kChatGptResource},
            {"scope", "openid profile email offline_access resource.invoke chatgpt.tokens.use.direct"},
            {"state", state},
            {"nonce", nonce},
            {"code_challenge", pkce_challenge(verifier)},
            {"code_challenge_method", "S256"}};
        if (existing_client.empty())
            fields.emplace_back("agent_name_hint", "Nubols Agent");
        if (!existing_client.empty() && !plan_scope(previous))
            fields.emplace_back("prompt", "consent");
        const auto authorize = std::string(kChatGptIssuer) + "/api/accounts/authorize?" + form_encode(fields);
        std::thread listener([&] {
            server.listen_after_bind();
        });
        // stop() before the listener runs is lost and join() then waits
        // forever, so only continue once it is listening.
        server.wait_until_ready();
        try {
            show_url(authorize);
        } catch (...) {
            server.stop();
            listener.join();
            throw;
        }
        {
            std::unique_lock lock(stop.mutex);
            stop.changed.wait_for(lock, std::chrono::minutes(5), [&] {
                return stop.received || stop.requested;
            });
            code = stop.code;
            client = stop.client;
            stop.code.clear();
            stop.client.clear();
            stop.callback_url.clear();
            stop.state.clear();
        }
        server.stop();
        listener.join();
        if (stop.requested)
            return {false, "ChatGPT sign-in cancelled."};
        if (code.empty())
            return {false, "ChatGPT sign-in was declined or timed out."};
        if (!existing_client.empty()) {
            if (!client.empty() && client != existing_client)
                return {false, "ChatGPT returned a different registration."};
            client = existing_client;
        }
        if (client.empty() || client == "dynamic_agent_client")
            return {false, "ChatGPT did not return a registered client ID."};
        const auto response = http_post_form(kChatGptToken, {{"grant_type", "authorization_code"},
                                                             {"client_id", client},
                                                             {"code", code},
                                                             {"code_verifier", verifier},
                                                             {"redirect_uri", redirect},
                                                             {"resource", kChatGptResource}});
        if (response.status != 200)
            return {false, "ChatGPT token exchange failed with HTTP " + std::to_string(response.status) + "."};
        const auto payload = json::parse(response.body, nullptr, false);
        const auto jwks = http_get_json("https://auth.openai.com/.well-known/jwks.json", "");
        const auto subject = jwks.status == 200 ? chatgpt_verify_id_token(string_field(payload, "id_token"), client, nonce,
                                                                          json::parse(jwks.body, nullptr, false), now_unix())
                                                : std::string{};
        if (subject.empty() || (!existing_client.empty() && subject != string_field(previous, "subject")))
            return {false, "ChatGPT returned an invalid or different account identity."};
        json doc = {{"client_id", client}, {"subject", subject}, {"id_token", string_field(payload, "id_token")}};
        if (!apply_chatgpt_tokens(doc, payload))
            return {false, "ChatGPT returned incomplete credentials."};
        nebula::runtime::CredentialTransaction file(chatgpt_token_path());
        const auto current = file.read();
        if (string_field(current, "client_id") != existing_client)
            return {false, "The ChatGPT connection changed while signing in. Try again."};
        if (stop.requested)
            return {false, "ChatGPT sign-in cancelled."};
        file.save(doc);
        return plan_scope(doc) ? CodexAuthResult{true, "ChatGPT plan connected. Use /models to select an account model."}
                               : CodexAuthResult{false, "Signed in, but ChatGPT plan usage was not authorized."};
    } catch (const std::exception&) {
        return {false, "Could not save or verify the ChatGPT connection."};
    }
}

struct BrowserLogin {
    std::mutex mutex;
    std::condition_variable ready;
    std::string id;
    std::string url;
    ChatGptLoginStatus status;
    LoginCancellation cancellation;
    std::thread worker;

    ~BrowserLogin() {
        cancellation.request();
        if (worker.joinable())
            worker.join();
    }
};

BrowserLogin& browser_login() {
    static BrowserLogin login;
    return login;
}
} // namespace

ChatGptLoginStart chatgpt_browser_login_start(bool notify_terminal) {
    auto& login = browser_login();
    std::unique_lock lock(login.mutex);
    if (login.status.status == "pending")
        return {{}, {}, "A ChatGPT sign-in is already in progress."};

    // Join the finished attempt before replacing the shared state.
    if (login.worker.joinable())
        login.worker.join();
    login.id = random_urlsafe(32);
    login.url.clear();
    login.cancellation.requested = false;
    login.worker = std::thread([&login, notify_terminal] {
        const auto result = run_chatgpt_login(
            [&login](const std::string& url) {
                const std::lock_guard lock(login.mutex);
                login.url = url;
                login.ready.notify_all();
            },
            login.cancellation);
        if (notify_terminal)
            emit_diagnostic({{"source", "auth"}, {"message", result.message}});
        const std::lock_guard lock(login.mutex);
        login.status = {result.ok ? "complete" : "error", result.message};
        login.url.clear();
        login.ready.notify_all();
    });
    login.status = {"pending", {}};
    login.ready.wait(lock, [&] {
        return !login.url.empty() || login.status.status != "pending";
    });
    return {login.id, login.url, login.status.message};
}

ChatGptLoginStatus chatgpt_browser_login_status(const std::string& id) {
    auto& login = browser_login();
    const std::lock_guard lock(login.mutex);
    if (login.id != id)
        return {"expired", "This ChatGPT sign-in has expired. Start a new one."};
    return login.status;
}

CodexAuthResult chatgpt_browser_login_callback(const std::string& id, const std::string& url) {
    auto& login = browser_login();
    const std::lock_guard flow_lock(login.mutex);
    if (login.id != id || login.status.status != "pending")
        return {false, "This ChatGPT sign-in is no longer pending. Start a new one."};
    auto& stop = login.cancellation;
    const std::lock_guard callback_lock(stop.mutex);
    if (stop.requested || stop.received || stop.callback_url.empty() || url.size() > 8192 ||
        url.find_first_of("\r\n#") != std::string::npos || url.compare(0, stop.callback_url.size() + 1, stop.callback_url + "?") != 0)
        return {false, "Paste the complete callback URL from this sign-in attempt."};
    httplib::Params params;
    // Parse each pair separately: httplib otherwise deduplicates identical
    // query pairs, hiding duplicate state/code parameters from validation.
    std::istringstream query(url.substr(stop.callback_url.size() + 1));
    std::string pair;
    while (std::getline(query, pair, '&'))
        httplib::detail::parse_query_text(pair, params);
    if (params.count("state") != 1 || params.find("state")->second != stop.state || params.count("code") > 1 ||
        params.count("client_id") > 1 || params.count("error") > 1 ||
        (!params.count("error") && (!params.count("code") || params.find("code")->second.empty())))
        return {false, "The callback does not match the pending ChatGPT sign-in."};
    stop.received = true;
    if (!params.count("error")) {
        stop.code = params.find("code")->second;
        stop.client = params.count("client_id") ? params.find("client_id")->second : "";
    }
    stop.changed.notify_one();
    return {true, "Callback accepted. Verifying the connection."};
}

void chatgpt_browser_login_cancel(const std::string& id) {
    auto& login = browser_login();
    const std::lock_guard lock(login.mutex);
    if (login.id == id && login.status.status == "pending")
        login.cancellation.request();
}

bool chatgpt_sign_out() {
    std::error_code error;
    const auto path = chatgpt_token_path();
    std::filesystem::remove(path + ".bak", error);
    error.clear();
    std::filesystem::remove(path, error);
    nebula::runtime::forget_plan_windows("codex");
    return !error;
}

bool chatgpt_has_credentials() {
    try {
        const auto doc = nebula::runtime::CredentialTransaction(chatgpt_token_path()).read();
        return plan_scope(doc) && !string_field(doc, "refresh_token").empty() && !string_field(doc, "client_id").empty();
    } catch (...) {
        return false;
    }
}

std::string chatgpt_access_token(std::string* error) {
    if (error)
        *error = "Connect an authorized ChatGPT plan with /auth chatgpt.";
    try {
        nebula::runtime::CredentialTransaction file(chatgpt_token_path());
        auto doc = file.read();
        if (!plan_scope(doc) || string_field(doc, "client_id").empty())
            return {};
        if (doc.value("expires_at", 0L) > now_unix() + 60)
            return string_field(doc, "access_token");
        const auto refresh = string_field(doc, "refresh_token");
        if (refresh.empty())
            return {};
        const auto response = http_post_form(kChatGptToken, {{"grant_type", "refresh_token"},
                                                             {"client_id", string_field(doc, "client_id")},
                                                             {"refresh_token", refresh},
                                                             {"resource", kChatGptResource}});
        const auto payload = json::parse(response.body, nullptr, false);
        if (response.status != 200) {
            const auto code = string_field(payload, "error");
            if (code == "invalid_grant" || code == "invalid_refresh_token" || code == "refresh_token_expired" ||
                code == "refresh_token_invalidated" || code == "refresh_token_reused") {
                doc.erase("access_token");
                doc.erase("refresh_token");
                doc.erase("expires_at");
                file.save(doc);
            } else if (error)
                *error = "ChatGPT token refresh is unavailable. Retry later.";
            return {};
        }
        if (!apply_chatgpt_tokens(doc, payload))
            return {};
        file.save(doc);
        return plan_scope(doc) ? string_field(doc, "access_token") : std::string{};
    } catch (...) {
        if (error)
            *error = "Could not read, refresh or save ChatGPT credentials.";
        return {};
    }
}

void chatgpt_reject_access_token(const std::string& token) {
    try {
        nebula::runtime::CredentialTransaction file(chatgpt_token_path());
        auto doc = file.read();
        if (!token.empty() && string_field(doc, "access_token") == token) {
            doc["expires_at"] = 0;
            file.save(doc);
        }
    } catch (...) {
        // Keep the provider error visible if local credential storage is unavailable.
    }
}

std::vector<CodexModelInfo> chatgpt_list_models(std::string* error) {
    std::string problem;
    const auto token = chatgpt_access_token(&problem);
    if (token.empty()) {
        if (error)
            *error = problem;
        return {};
    }
    // Pickers list models repeatedly; reuse the last successful catalog for
    // this access token briefly. A refreshed or rejected token fetches again.
    static std::mutex cache_mutex;
    static std::string cached_token;
    static std::chrono::steady_clock::time_point cache_expires;
    static std::vector<CodexModelInfo> cached_models;
    {
        const std::lock_guard lock(cache_mutex);
        if (cached_token == token && std::chrono::steady_clock::now() < cache_expires)
            return cached_models;
    }
    const auto response = http_get_json(std::string(kChatGptResource) + "/models", token);
    if (response.status == 401)
        chatgpt_reject_access_token(token);
    auto doc = json::parse(response.body, nullptr, false);
    if (response.status != 200 || !doc.is_object() || !doc.contains("models") || !doc["models"].is_array()) {
        if (error)
            *error = "ChatGPT account model discovery failed.";
        return {};
    }
    auto models = chatgpt_parse_models(doc);
    const std::lock_guard lock(cache_mutex);
    cached_token = token;
    cached_models = models;
    cache_expires = std::chrono::steady_clock::now() + std::chrono::minutes(5);
    return models;
}

std::vector<CodexModelInfo> chatgpt_parse_models(const json& doc) {
    if (!doc.is_object() || !doc.contains("models") || !doc["models"].is_array())
        return {};
    std::vector<CodexModelInfo> models;
    for (const auto& item : doc["models"]) {
        if (!item.is_object() || string_field(item, "visibility") != "list" ||
            (item.contains("supported_in_api") && item["supported_in_api"] != true))
            continue;
        auto slug = string_field(item, "slug");
        if (slug.empty())
            continue;
        auto name = string_field(item, "display_name");
        if (item.contains("context_window") && item["context_window"].is_number_integer())
            record_model_context_window("openai-chatgpt", slug, item["context_window"].get<int>());
        models.push_back({std::move(slug), std::move(name), string_field(item, "description")});
    }
    return models;
}
