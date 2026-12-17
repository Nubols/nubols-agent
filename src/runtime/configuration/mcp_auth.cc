#include "runtime/configuration/mcp_auth.hpp"
#include "config/env.hpp"
#include "platform/tls.hpp"
#include "runtime/configuration/credential_store.hpp"
#include "runtime/execution/background_events.hpp"
#include "runtime/paths.hpp"
#include "util/crypto.hpp"
#include "util/json_io.hpp"
#include <algorithm>
#include <cctype>
#include <chrono>
#include <curl/curl.h>
#include <filesystem>
#include <map>
#include <mutex>
#include <stdexcept>
#include <sys/stat.h>

namespace nebula::runtime {
using json = nlohmann::json;
namespace {
long long now() {
    return std::chrono::duration_cast<std::chrono::seconds>(std::chrono::system_clock::now().time_since_epoch()).count();
}
std::string lower(std::string text) {
    std::transform(text.begin(), text.end(), text.begin(), [](unsigned char c) {
        return std::tolower(c);
    });
    return text;
}
struct Url {
    std::string scheme, host, path, origin, canonical;
};
Url parse_url(const std::string& text) {
    CURLU* handle = curl_url();
    if (!handle)
        throw std::runtime_error("cannot parse authorization URL");
    auto part = [&](CURLUPart field) {
        char* value = nullptr;
        std::string result;
        if (curl_url_get(handle, field, &value, 0) == CURLUE_OK) {
            result = value;
            curl_free(value);
        }
        return result;
    };
    if (curl_url_set(handle, CURLUPART_URL, text.c_str(), 0) != CURLUE_OK) {
        curl_url_cleanup(handle);
        throw std::runtime_error("invalid authorization URL");
    }
    Url url;
    url.scheme = lower(part(CURLUPART_SCHEME));
    url.host = lower(part(CURLUPART_HOST));
    url.path = part(CURLUPART_PATH);
    const auto port = part(CURLUPART_PORT), user = part(CURLUPART_USER), password = part(CURLUPART_PASSWORD),
               fragment = part(CURLUPART_FRAGMENT), query = part(CURLUPART_QUERY);
    curl_url_cleanup(handle);
    const bool local = url.host == "127.0.0.1" || url.host == "localhost" || url.host == "[::1]";
    if ((url.scheme != "https" && !(url.scheme == "http" && local)) || !user.empty() || !password.empty() || !fragment.empty())
        throw std::runtime_error(
            "authorization URLs require HTTPS (HTTP is allowed only on loopback), without credentials or fragments");
    url.origin = url.scheme + "://" + url.host + (port.empty() ? "" : ":" + port);
    url.canonical = url.origin + (url.path == "/" ? "" : url.path) + (query.empty() ? "" : "?" + query);
    return url;
}
std::string base64(const unsigned char* bytes, size_t size, bool url = true) {
    std::string encoded = nebula::util::base64_encode_bytes(bytes, size);
    if (url) {
        for (char& c : encoded) {
            if (c == '+')
                c = '-';
            if (c == '/')
                c = '_';
        }
        while (!encoded.empty() && encoded.back() == '=')
            encoded.pop_back();
    }
    return encoded;
}
std::string random() {
    unsigned char bytes[32];
    if (!nebula::util::random_bytes(bytes, sizeof(bytes)))
        throw std::runtime_error("cannot generate authorization nonce");
    return base64(bytes, sizeof(bytes));
}
std::string hash(const std::string& text) {
    unsigned char digest[nebula::util::kSha256DigestLength];
    nebula::util::sha256(text.data(), text.size(), digest);
    return base64(digest, sizeof(digest));
}
std::string escape(const std::string& value) {
    CURL* curl = curl_easy_init();
    if (!curl)
        throw std::runtime_error("cannot encode authorization request");
    char* encoded = curl_easy_escape(curl, value.c_str(), static_cast<int>(value.size()));
    std::string result = encoded ? encoded : "";
    curl_free(encoded);
    curl_easy_cleanup(curl);
    if (!encoded)
        throw std::runtime_error("cannot encode authorization request");
    return result;
}
std::string form(const std::map<std::string, std::string>& values) {
    std::string result;
    for (const auto& [key, value] : values) {
        if (!result.empty())
            result += "&";
        result += escape(key) + "=" + escape(value);
    }
    return result;
}
struct Response {
    long status = 0;
    json data;
};
Response request(const std::string& url, const std::string& body = "", bool json_body = false, const std::string& authorization = "") {
    (void)parse_url(url);
    CURL* curl = curl_easy_init();
    nebula::platform::configure_curl_tls(curl);
    if (!curl)
        throw std::runtime_error("cannot initialize authorization HTTP request");
    std::string text;
    curl_slist* headers = nullptr;
    headers = curl_slist_append(headers, "Accept: application/json");
    if (!body.empty())
        headers = curl_slist_append(headers,
                                    json_body ? "Content-Type: application/json" : "Content-Type: application/x-www-form-urlencoded");
    if (!authorization.empty())
        headers = curl_slist_append(headers, authorization.c_str());
    curl_easy_setopt(curl, CURLOPT_URL, url.c_str());
    curl_easy_setopt(curl, CURLOPT_HTTPHEADER, headers);
    curl_easy_setopt(curl, CURLOPT_TIMEOUT_MS, 10000L);
    curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT_MS, 5000L);
    curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);
    if (!body.empty())
        curl_easy_setopt(curl, CURLOPT_POSTFIELDS, body.c_str());
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, &text);
    curl_easy_setopt(
        curl, CURLOPT_WRITEFUNCTION, +[](char* bytes, size_t size, size_t count, void* data) -> size_t {
            auto* output = static_cast<std::string*>(data);
            const auto n = size * count;
            if (output->size() + n > 1024 * 1024)
                return 0;
            output->append(bytes, n);
            return n;
        });
    const auto error = curl_easy_perform(curl);
    Response result;
    curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &result.status);
    curl_slist_free_all(headers);
    curl_easy_cleanup(curl);
    if (error != CURLE_OK)
        throw std::runtime_error("authorization HTTP request failed");
    result.data = json::parse(text, nullptr, false);
    return result;
}
json object(const Response& response) {
    if (response.status < 200 || response.status >= 300 || !response.data.is_object())
        throw std::runtime_error("authorization endpoint returned an invalid response");
    return response.data;
}
std::string parameter(const std::string& header, const std::string& key) {
    const auto text = lower(header);
    auto bearer = text.find("bearer ");
    if (bearer == std::string::npos)
        return "";
    auto begin = text.find(key + "=", bearer + 7);
    if (begin == std::string::npos)
        return "";
    begin += key.size() + 1;
    if (begin >= header.size())
        return "";
    if (header[begin] != '"')
        return header.substr(begin, header.find_first_of(", \r\n", begin) - begin);
    std::string value;
    for (++begin; begin < header.size(); ++begin) {
        if (header[begin] == '"')
            break;
        if (header[begin] == '\\' && begin + 1 < header.size())
            ++begin;
        value += header[begin];
    }
    return value;
}
std::string key_for(const json& config) {
    return hash(canonical_mcp_resource(config.at("url").get<std::string>()) + "\n" + config.value("oauth", json::object()).dump());
}
std::filesystem::path credential_path(const std::string& key) {
    return nebula_root() / "oauth" / "mcp" / (key + ".json");
}
struct Flow {
    std::string key, resource, redirect, verifier, name;
    json record;
    long long expires;
    json baseline;
};
std::mutex mutex;
std::map<std::string, Flow> pending;
std::map<std::string, std::string> challenges;
json token_request(json record, std::map<std::string, std::string> fields, CredentialTransaction& transaction) {
    fields["client_id"] = record.at("client_id");
    fields["resource"] = record.at("resource");
    std::string authorization;
    const auto secret = record.value("client_secret", "");
    if (!secret.empty() && record.value("auth_method", "client_secret_basic") != "none") {
        if (record.value("auth_method", "client_secret_basic") == "client_secret_post")
            fields["client_secret"] = secret;
        else {
            const auto value = escape(record.at("client_id").get<std::string>()) + ":" + escape(secret);
            authorization =
                "Authorization: Basic " + base64(reinterpret_cast<const unsigned char*>(value.data()), value.size(), false);
        }
    }
    auto response = request(record.at("token_endpoint"), form(fields), false, authorization);
    if (response.data.is_object() && response.data.value("error", "") == "invalid_grant") {
        if (fields["grant_type"] == "refresh_token") {
            record.erase("access_token");
            record.erase("refresh_token");
            transaction.save(record);
        }
        throw std::runtime_error("MCP authorization expired; sign in again");
    }
    auto token = object(response);
    const auto access = token.value("access_token", "");
    if (access.empty() || access.find_first_of("\r\n") != std::string::npos || lower(token.value("token_type", "")) != "bearer")
        throw std::runtime_error("authorization endpoint returned an invalid bearer token");
    record["access_token"] = access;
    if (token.contains("refresh_token"))
        record["refresh_token"] = token.at("refresh_token");
    record["expires_at"] = token.contains("expires_in") ? now() + token.at("expires_in").get<long long>() : 0;
    transaction.save(record);
    return record;
}
} // namespace
std::string canonical_mcp_resource(const std::string& url) {
    return parse_url(url).canonical;
}
json begin_mcp_authorization(const std::string& name, const json& config, const std::string& redirect_uri,
                             const std::string& challenge) {
    const auto resource = parse_url(config.at("url"));
    (void)parse_url(redirect_uri);
    const auto key = key_for(config);
    std::string header = challenge;
    {
        std::lock_guard<std::mutex> lock(mutex);
        if (header.empty())
            header = challenges[key];
    }
    auto metadata_url = parameter(header, "resource_metadata");
    json metadata;
    if (!metadata_url.empty())
        metadata = object(request(metadata_url));
    else {
        auto response =
            request(resource.origin + "/.well-known/oauth-protected-resource" + (resource.path == "/" ? "" : resource.path));
        if (response.status == 404 && resource.path != "/")
            response = request(resource.origin + "/.well-known/oauth-protected-resource");
        metadata = object(response);
    }
    if (canonical_mcp_resource(metadata.at("resource")) != resource.canonical)
        throw std::runtime_error("MCP resource metadata identifies a different resource");
    const auto issuers = metadata.at("authorization_servers");
    if (!issuers.is_array() || issuers.empty())
        throw std::runtime_error("MCP resource metadata has no authorization server");
    const auto issuer = issuers[0].get<std::string>();
    const auto issuer_url = parse_url(issuer);
    json server;
    for (const auto& url :
         {issuer_url.origin + "/.well-known/oauth-authorization-server" + (issuer_url.path == "/" ? "" : issuer_url.path),
          issuer_url.origin + "/.well-known/openid-configuration" + (issuer_url.path == "/" ? "" : issuer_url.path),
          issuer_url.canonical + "/.well-known/openid-configuration"}) {
        auto response = request(url);
        if (response.status == 404)
            continue;
        server = object(response);
        break;
    }
    if (!server.is_object() || server.value("issuer", "") != issuer)
        throw std::runtime_error("authorization metadata issuer mismatch");
    (void)parse_url(server.at("authorization_endpoint"));
    (void)parse_url(server.at("token_endpoint"));
    auto methods = server.value("code_challenge_methods_supported", json::array());
    if (std::find(methods.begin(), methods.end(), "S256") == methods.end())
        throw std::runtime_error("authorization server does not support PKCE S256");
    json options = config.value("oauth", json::object());
    json baseline;
    {
        CredentialTransaction transaction(credential_path(key).string());
        baseline = transaction.read();
    }
    json record = baseline;
    if (record.value("issuer", issuer) != issuer)
        record = json::object();
    const auto previous_client = record.value("client_id", "");
    std::string client = options.value("client_id", previous_client);
    if (!options.contains("client_id") && record.value("dynamic_client", false) && record.value("redirect_uri", "") != redirect_uri)
        client.clear();
    std::string secret = expand_env_vars(options.value("client_secret", record.value("client_secret", "")));
    if (client.empty() && server.value("client_id_metadata_document_supported", false))
        client = options.value("client_metadata_url", "");
    if (!client.empty() && client.find("://") != std::string::npos) {
        const auto document = parse_url(client);
        if (document.scheme != "https" || document.path == "/")
            throw std::runtime_error("client metadata URL must use HTTPS and have a path");
    }
    if (client.empty() && server.contains("registration_endpoint")) {
        const auto registration = object(request(server.at("registration_endpoint"),
                                                 json{{"client_name", "Nubols"},
                                                      {"redirect_uris", json::array({redirect_uri})},
                                                      {"grant_types", json::array({"authorization_code", "refresh_token"})},
                                                      {"response_types", json::array({"code"})},
                                                      {"token_endpoint_auth_method", "none"}}
                                                     .dump(),
                                                 true));
        client = registration.at("client_id");
        secret = registration.value("client_secret", "");
        record["dynamic_client"] = true;
        record["auth_method"] = registration.value("token_endpoint_auth_method", "none");
    }
    if (client.empty())
        throw std::runtime_error("MCP authorization needs a preregistered oauth.client_id");
    if (client != previous_client) {
        record.erase("access_token");
        record.erase("refresh_token");
    }
    record["redirect_uri"] = redirect_uri;
    record.update({{"key", key},
                   {"resource", resource.canonical},
                   {"issuer", issuer},
                   {"client_id", client},
                   {"token_endpoint", server.at("token_endpoint")},
                   {"client_secret", secret}});
    if (options.contains("token_endpoint_auth_method"))
        record["auth_method"] = options.at("token_endpoint_auth_method");
    const auto method = record.value("auth_method", secret.empty() ? "none" : "client_secret_basic");
    if (method != "none" && method != "client_secret_basic" && method != "client_secret_post")
        throw std::runtime_error("unsupported MCP token endpoint authentication method");
    record["auth_method"] = method;
    auto scope = parameter(header, "scope");
    if (scope.empty() && metadata.contains("scopes_supported"))
        for (const auto& item : metadata["scopes_supported"]) {
            if (!scope.empty())
                scope += " ";
            scope += item.get<std::string>();
        }
    const auto verifier = random(), state = random();
    std::map<std::string, std::string> values{{"response_type", "code"},          {"client_id", client},
                                              {"redirect_uri", redirect_uri},     {"state", state},
                                              {"code_challenge", hash(verifier)}, {"code_challenge_method", "S256"},
                                              {"resource", resource.canonical}};
    if (!scope.empty())
        values["scope"] = scope;
    const std::string endpoint = server.at("authorization_endpoint");
    {
        std::lock_guard<std::mutex> lock(mutex);
        for (auto it = pending.begin(); it != pending.end();) {
            if (it->second.expires < now())
                it = pending.erase(it);
            else
                ++it;
        }
        if (pending.size() >= 8)
            throw std::runtime_error("too many pending MCP authorization requests");
        pending.emplace(state, Flow{key, resource.canonical, redirect_uri, verifier, name, record, now() + 300, baseline});
    }
    return {{"type", "mcp_authorization"},
            {"server", name},
            {"state", state},
            {"status", "pending"},
            {"authorization_url", endpoint + (endpoint.find('?') == std::string::npos ? "?" : "&") + form(values)}};
}
json complete_mcp_authorization(const std::string& state, const std::string& code) {
    Flow flow;
    {
        std::lock_guard<std::mutex> lock(mutex);
        auto it = pending.find(state);
        if (it == pending.end() || it->second.expires < now())
            throw std::runtime_error("unknown or expired MCP authorization state");
        flow = std::move(it->second);
        pending.erase(it);
    }
    if (code.empty())
        throw std::runtime_error("MCP authorization code is required");
    std::lock_guard<std::mutex> exchange_lock(mutex);
    CredentialTransaction transaction(credential_path(flow.key).string());
    if (transaction.read() != flow.baseline)
        throw std::runtime_error("MCP credentials changed during authorization; restart sign-in");
    (void)token_request(
        flow.record,
        {{"grant_type", "authorization_code"}, {"code", code}, {"redirect_uri", flow.redirect}, {"code_verifier", flow.verifier}},
        transaction);
    return {{"type", "mcp_authorization"}, {"server", flow.name}, {"status", "authorized"}};
}
void cancel_mcp_authorization(const std::string& state) {
    std::lock_guard<std::mutex> lock(mutex);
    pending.erase(state);
}
std::string mcp_access_token(const json& config, bool refresh, const std::string& rejected_token) {
    const auto path = credential_path(key_for(config)).string();
    // A forced refresh follows rejection of the token observed before waiting.
    // If another process already replaced it, use the new valid token.
    std::string observed_token = rejected_token;
    if (refresh && observed_token.empty()) {
        CredentialTransaction observation(path);
        observed_token = observation.read().value("access_token", "");
    }
    std::lock_guard<std::mutex> lock(mutex);
    CredentialTransaction transaction(path);
    auto record = transaction.read();
    if (record.empty())
        return "";
    if ((!refresh || record.value("access_token", "") != observed_token) && record.contains("access_token") &&
        (record.value("expires_at", 0LL) == 0 || record.value("expires_at", 0LL) > now() + 30))
        return record.at("access_token");
    const auto token = record.value("refresh_token", "");
    if (token.empty())
        return "";
    return token_request(record, {{"grant_type", "refresh_token"}, {"refresh_token", token}}, transaction).at("access_token");
}
void note_mcp_authorization(const std::string& name, const json& config, long status, const std::string& challenge) {
    {
        std::lock_guard<std::mutex> lock(mutex);
        const auto key = key_for(config);
        if (challenges.size() >= 32)
            challenges.erase(challenges.begin());
        challenges[key] = challenge;
    }
    emit_diagnostic({{"source", "mcp"},
                     {"event", "mcp_authorization"},
                     {"server", name},
                     {"status", "authorization_required"},
                     {"http_status", status},
                     {"scope", parameter(challenge, "scope")},
                     {"message", "MCP authorization required for " + name}});
}
} // namespace nebula::runtime
