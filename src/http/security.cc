#include "http/security.hpp"
#include "http/wsl_bridge.hpp"
#include "runtime/paths.hpp"

#include "config/config.hpp"
#include "config/env.hpp"
#include "hooks/hooks_runner.hpp"
#include "http/phone_access.hpp"
#include "http/phone_rules.hpp"
#include "http/response.hpp"
#include "runtime/execution/run_registry.hpp"
#include "session/ask_first.hpp"
#include "session/session.hpp"
#include "util/debug_log.hpp"

#include "platform/fs.hpp"
#include "util/crypto.hpp"

#include <algorithm>
#include <cerrno>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <stdexcept>
#include <string_view>

namespace fs = std::filesystem;

std::string random_http_token() {
    unsigned char bytes[32];
    if (!nebula::util::random_bytes(bytes, sizeof(bytes)))
        return "";
    static constexpr char hex[] = "0123456789abcdef";
    std::string token;
    token.reserve(sizeof(bytes) * 2);
    for (unsigned char byte : bytes) {
        token.push_back(hex[byte >> 4]);
        token.push_back(hex[byte & 0x0f]);
    }
    return token;
}

namespace {

std::string trim(const std::string& value) {
    const auto first = value.find_first_not_of(" \t\r\n");
    if (first == std::string::npos)
        return "";
    const auto last = value.find_last_not_of(" \t\r\n");
    return value.substr(first, last - first + 1);
}

std::string read_token_file(const fs::path& path) {
    std::ifstream input(path, std::ios::binary);
    if (!input.is_open())
        return "";
    std::string token((std::istreambuf_iterator<char>(input)), std::istreambuf_iterator<char>());
    if (!token.empty())
        nebula::platform::restrict_file_permissions(path);
    return trim(std::move(token));
}

std::string load_or_create_token() {
    const fs::path path = fs::path(nebula_dir()) / "http-token";
    if (std::string existing = read_token_file(path); !existing.empty())
        return existing;

    std::error_code ec;
    fs::create_directories(path.parent_path(), ec);
    if (ec)
        return "";

    const std::string generated = random_http_token();
    if (generated.empty())
        return "";

    const std::string payload = generated + "\n";
    if (nebula::platform::create_new_file(path, payload.data(), payload.size(), 0600))
        return generated;
    if (fs::exists(path, ec))
        return read_token_file(path);
    return "";
}

std::vector<std::string> split_origins(const std::string& value) {
    std::vector<std::string> origins;
    std::size_t start = 0;
    while (start <= value.size()) {
        const std::size_t comma = value.find(',', start);
        std::string origin = trim(value.substr(start, comma == std::string::npos ? std::string::npos : comma - start));
        if (!origin.empty())
            origins.push_back(std::move(origin));
        if (comma == std::string::npos)
            break;
        start = comma + 1;
    }
    return origins;
}

bool constant_time_equal(std::string_view left, std::string_view right) {
    const std::size_t size = left.size() > right.size() ? left.size() : right.size();
    std::size_t difference = left.size() ^ right.size();
    for (std::size_t i = 0; i < size; ++i) {
        const unsigned char lhs = i < left.size() ? static_cast<unsigned char>(left[i]) : 0;
        const unsigned char rhs = i < right.size() ? static_cast<unsigned char>(right[i]) : 0;
        difference |= static_cast<std::size_t>(lhs ^ rhs);
    }
    return difference == 0;
}

bool origin_allowed(const httplib::Request& request, const HttpSecurityConfig& config) {
    if (!request.has_header("Origin"))
        return false;
    const std::string origin = request.get_header_value("Origin");
    for (const auto& allowed : config.allowed_origins)
        if (constant_time_equal(origin, allowed))
            return true;
    return config.phones && config.phones->origin_allowed(origin);
}

void apply_cors(const httplib::Request& request, httplib::Response& response, const HttpSecurityConfig& config) {
    if (!origin_allowed(request, config))
        return;
    response.set_header("Access-Control-Allow-Origin", request.get_header_value("Origin"));
    nebula::http::set_cors(response);
    response.set_header("Vary", "Origin");
    // A phone is far away: ask it for permission once, not before every request.
    if (config.phones && config.phones->origin_allowed(request.get_header_value("Origin")))
        response.set_header("Access-Control-Max-Age", "600");
}

std::string bearer(const httplib::Request& request) {
    if (!request.has_header("Authorization"))
        return "";
    const std::string value = request.get_header_value("Authorization");
    static constexpr std::string_view prefix = "Bearer ";
    if (value.size() < prefix.size() || value.compare(0, prefix.size(), prefix) != 0)
        return "";
    return value.substr(prefix.size());
}

// The owner's token works only from this computer: one read out of a file by an
// agent must not open more over the network than the phone already may.
bool is_owner(const httplib::Request& request, const HttpSecurityConfig& config) {
    return constant_time_equal(bearer(request), config.bearer_token) &&
           !(config.phones && nebula::http::PhoneAccess::from_network(request));
}

bool chat_is_busy(const std::string& chat) {
    const auto runs = RunRegistry::instance().snapshot();
    return !queued_work(chat).empty() || std::any_of(runs.begin(), runs.end(), [&](const auto& run) {
        return run.chat_name == chat;
    });
}

// A turn the owner starts, from the app or a terminal.
std::string owner_message_chat(const httplib::Request& request) {
    if (nebula::http::phone_path_writes(request.method, request.path))
        return nebula::http::phone_path_chat(request.path);
    static const std::string prefix = "/frontend/chats/", suffix = "/turns";
    const auto& path = request.path;
    if (request.method == "POST" && path.size() > prefix.size() + suffix.size() && path.rfind(prefix, 0) == 0 &&
        path.compare(path.size() - suffix.size(), suffix.size(), suffix) == 0)
        return path.substr(prefix.size(), path.size() - prefix.size() - suffix.size());
    return "";
}

httplib::Server::HandlerResponse refuse(httplib::Response& response, const std::string& reason) {
    // Not 401: a phone reads that as having been removed.
    response.status = 403;
    response.set_content(json{{"error", reason}}.dump(), "application/json");
    return httplib::Server::HandlerResponse::Handled;
}

// Ends a stream once its phone is removed or may no longer see the session, and
// keeps events about sessions it may not see from it.
httplib::ContentProvider for_phone(std::shared_ptr<nebula::http::PhoneAccess> phones, std::string id, std::string chat,
                                   bool every_chat, bool terminal, httplib::ContentProvider next) {
    return [phones = std::move(phones), id = std::move(id), chat = std::move(chat), every_chat, terminal,
            next = std::move(next)](size_t offset, size_t length, httplib::DataSink& sink) {
        const auto grant = phones->grant_of(id);
        if (!grant || (terminal ? !grant->terminal : !chat.empty() && !grant->may_see(chat)))
            return false;
        if (!every_chat || !grant->chats)
            return next(offset, length, sink);
        httplib::DataSink filtered;
        filtered.is_writable = sink.is_writable;
        filtered.done = sink.done;
        filtered.done_with_trailer = sink.done_with_trailer;
        // Each write is one whole event, or a comment that keeps the line open.
        filtered.write = [&](const char* data, size_t size) {
            const std::string event(data, size);
            if (event.rfind(':', 0) == 0)
                return sink.write(data, size);
            json body = event.rfind("data: ", 0) == 0 ? json::parse(event.substr(6), nullptr, false) : json();
            if (!nebula::http::filter_phone_chats(*grant, body))
                return true;
            const std::string kept = "data: " + body.dump() + "\n\n";
            return sink.write(kept.data(), kept.size());
        };
        return next(offset, length, filtered);
    };
}

} // namespace

HttpSecurityConfig load_http_security_config() {
    const json config = load_config();
    HttpSecurityConfig security;

    if (const char* bind = std::getenv("NUBOLS_HTTP_BIND"); bind && *bind)
        security.bind_address = bind;
    else
        security.bind_address = config.value("http_bind", "127.0.0.1");

    if (const char* token = std::getenv("NUBOLS_HTTP_TOKEN"); token && *token)
        security.bearer_token = token;
    else if (config.contains("http_token") && config["http_token"].is_string())
        security.bearer_token = expand_env_vars(config["http_token"].get<std::string>());
    if (security.bearer_token.empty())
        security.bearer_token = load_or_create_token();

    if (const char* origins = std::getenv("NUBOLS_HTTP_ALLOWED_ORIGINS"); origins && *origins) {
        security.allowed_origins = split_origins(origins);
    } else if (config.contains("http_allowed_origins") && config["http_allowed_origins"].is_array()) {
        for (const auto& origin : config["http_allowed_origins"])
            if (origin.is_string())
                security.allowed_origins.push_back(origin.get<std::string>());
    }

    if (auto error = http_security_error(security))
        throw std::runtime_error(*error);
    return security;
}

int load_http_port() {
    const char* override = std::getenv("NUBOLS_HTTP_PORT");
    if (!override)
        return load_config().value("port", 7777);
    const std::string value(override);
    if (value.empty() || value.size() > 5 || value.find_first_not_of("0123456789") != std::string::npos)
        throw std::runtime_error("NUBOLS_HTTP_PORT must be an integer from 1 to 65535");
    const int port = std::stoi(value);
    if (port < 1 || port > 65535)
        throw std::runtime_error("NUBOLS_HTTP_PORT must be an integer from 1 to 65535");
    return port;
}

std::optional<std::string> http_security_error(const HttpSecurityConfig& config) {
    if (config.bind_address.empty())
        return "HTTP bind address cannot be empty";
    if (config.bearer_token.empty())
        return "HTTP bearer token is required; refusing unauthenticated control plane";
    // Beyond loopback the token is the only barrier to running commands, so a
    // short hand-written one is refused. Generated tokens are 64 characters.
    const bool loopback = config.bind_address == "127.0.0.1" || config.bind_address == "::1" || config.bind_address == "localhost" ||
                          config.bind_address.rfind("127.", 0) == 0;
    if (!loopback && config.bearer_token.size() < 32)
        return "HTTP bearer token must be at least 32 characters when binding to " + config.bind_address +
               "; unset NUBOLS_HTTP_TOKEN to use the generated token";
    for (const auto& origin : config.allowed_origins)
        if (origin == "*")
            return "Wildcard HTTP CORS origins are not allowed";
    return std::nullopt;
}

void install_http_security(httplib::Server& server, const HttpSecurityConfig& config) {
    if (auto error = http_security_error(config))
        throw std::invalid_argument(*error);

    server.set_pre_routing_handler([config](const httplib::Request& request, httplib::Response& response) {
        nebula::runtime::files_changed(); // the runtime on Windows may have
        // Messages, steers, stops and approvals; GETs (polling, streams) would drown them.
        if (request.method != "GET" && request.method != "OPTIONS")
            nebula::debug::write("http.received", {{"method", request.method}, {"path", request.path}});
        if (request.method == "OPTIONS") {
            if (!origin_allowed(request, config)) {
                response.status = 403;
                response.set_content(R"({"error":"origin not allowed"})", "application/json");
            } else {
                response.status = 204;
                apply_cors(request, response, config);
            }
            return httplib::Server::HandlerResponse::Handled;
        }
        const bool public_health = request.method == "GET" && (request.path == "/" || request.path == "/health" ||
                                                               request.path == "/health/live" || request.path == "/health/ready");
        // A phone has no token yet: it shows its one-time code, or signs with its key.
        const bool pairing = config.phones && config.phones->on() && request.method == "POST" &&
                             (request.path == "/phone-access/claim" || request.path == "/phone-access/session");
        if (public_health || pairing)
            return httplib::Server::HandlerResponse::Unhandled;
        if (is_owner(request, config)) {
            // The owner is back in this session: it follows its own mode again,
            // unless a phone's message still waits there.
            if (const auto chat = owner_message_chat(request); config.phones && !chat.empty() && nebula::session::asks_first(chat) &&
                                                               !chat_is_busy(chat) &&
                                                               !request.has_header(nebula::http::wsl::kAsksFirst))
                nebula::session::set_ask_first(chat, false);
            return httplib::Server::HandlerResponse::Unhandled;
        }
        if (const auto phone = config.phones ? config.phones->visitor(request) : std::nullopt) {
            const std::string reason =
                nebula::http::phone_refusal(phone->grant, request.method, request.path, request.get_param_value("chat"));
            // Its list is trimmed after the route has answered (see below), when
            // a compressed one could no longer be read.
            if (phone->grant.chats && nebula::http::lists_chats(request.path))
                const_cast<httplib::Request&>(request).headers.erase("Accept-Encoding");
            return reason.empty() ? httplib::Server::HandlerResponse::Unhandled : refuse(response, reason);
        }

        response.status = 401;
        response.set_header("WWW-Authenticate", "Bearer");
        response.set_content(R"({"error":"authentication required"})", "application/json");
        return httplib::Server::HandlerResponse::Handled;
    });

    server.set_post_routing_handler([config](const httplib::Request& request, httplib::Response& response) {
        nebula::runtime::files_changed(); // and this request
        if (!response.has_header("Access-Control-Allow-Origin"))
            apply_cors(request, response, config);
        if (!config.phones || is_owner(request, config))
            return;
        const auto phone = config.phones->visitor(request);
        if (!phone)
            return;
        const std::string chat = nebula::http::phone_path_chat(request.path);
        if (response.content_provider_)
            response.content_provider_ =
                for_phone(config.phones, phone->id, chat, request.path == "/runs/events",
                          nebula::http::phone_path_terminal(request.method, request.path), std::move(response.content_provider_));
        else if (phone->grant.chats && nebula::http::lists_chats(request.path) && response.status < 300) {
            json body = json::parse(response.body, nullptr, false);
            if (!nebula::http::filter_phone_chats(phone->grant, body))
                body = json::object();
            response.set_content(body.dump(), "application/json");
            response.headers.erase("Content-Length");
            response.set_header("Content-Length", std::to_string(response.body.size()));
        }
    });
}

httplib::Server::HandlerWithResponse http_message_policy(const HttpSecurityConfig& config,
                                                         std::shared_ptr<nebula::http::StreamSlots> streams) {
    return [config, streams = std::move(streams)](const httplib::Request& request, httplib::Response& response) {
        const auto pass_on = [&](bool asks_first) {
            return nebula::http::wsl::pass_on(request, response, asks_first, streams) ? httplib::Server::HandlerResponse::Handled
                                                                                      : httplib::Server::HandlerResponse::Unhandled;
        };
        if (is_owner(request, config)) {
            // A phone's message, from the runtime on Windows this one works for.
            if (request.has_header(nebula::http::wsl::kAsksFirst) && nebula::http::phone_path_writes(request.method, request.path))
                nebula::session::set_ask_first(nebula::http::phone_path_chat(request.path), true);
            return pass_on(false);
        }
        const auto phone = config.phones ? config.phones->visitor(request) : std::nullopt;
        if (!phone)
            return httplib::Server::HandlerResponse::Unhandled; // pairing or a health check
        if (const auto reason = nebula::http::phone_body_refusal(phone->grant, request.method, request.path, request.body);
            !reason.empty())
            return refuse(response, reason);
        const bool asks_first =
            phone->grant.level == nebula::http::PhoneLevel::Ask && nebula::http::phone_path_writes(request.method, request.path);
        if (pass_on(asks_first) == httplib::Server::HandlerResponse::Handled)
            return httplib::Server::HandlerResponse::Handled;
        if (asks_first)
            nebula::session::set_ask_first(nebula::http::phone_path_chat(request.path), true);
        return httplib::Server::HandlerResponse::Unhandled;
    };
}
