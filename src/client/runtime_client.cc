#include "client/runtime_client.hpp"

#include "client/https.hpp"
#include "httplib.h"

#include <atomic>
#include <thread>

using json = nlohmann::json;

namespace nebula::client {
namespace {

constexpr auto kConnectTimeout = std::chrono::seconds(5);
// Some requests list models or start servers; streams send keepalives.
constexpr auto kReadTimeout = std::chrono::seconds(120);

std::unique_ptr<httplib::Client> connection(const Endpoint& endpoint) {
    std::unique_ptr<httplib::Client> client;
    if (!endpoint.socket_path.empty()) {
        client = std::make_unique<httplib::Client>(endpoint.socket_path, 80);
        client->set_address_family(AF_UNIX);
    } else {
        client = std::make_unique<httplib::Client>(endpoint.host, endpoint.port);
        client->set_tcp_nodelay(true);
    }
    client->set_connection_timeout(kConnectTimeout);
    client->set_read_timeout(kReadTimeout);
    client->set_write_timeout(kReadTimeout);
    return client;
}

httplib::Headers headers(const Endpoint& endpoint) {
    httplib::Headers out = {{"Host", "localhost"}};
    if (!endpoint.token.empty())
        out.emplace("Authorization", "Bearer " + endpoint.token);
    return out;
}

std::string with_query(const std::string& path, const Query& query) {
    std::string out = path;
    for (const auto& [key, value] : query)
        out +=
            (out.size() == path.size() ? "?" : "&") + httplib::encode_uri_component(key) + "=" + httplib::encode_uri_component(value);
    return out;
}

[[noreturn]] void refuse(int status, const std::string& text) {
    auto body = json::parse(text, nullptr, false);
    std::string message = body.is_object() && body.contains("error") && body["error"].is_string() ? body["error"].get<std::string>()
                          : body.is_discarded()                                                   ? text
                                                                                                  : std::string{};
    if (message.empty())
        message = "The runtime answered with status " + std::to_string(status);
    throw RuntimeError(status, message, body.is_discarded() ? json{} : std::move(body));
}

} // namespace

std::string route(std::initializer_list<std::string> parts) {
    std::string out;
    for (const auto& part : parts)
        out += "/" + httplib::encode_uri_component(part);
    return out;
}

// ── Events ───────────────────────────────────────────────────────────────────

bool EventParser::feed(const char* data, std::size_t size, const std::function<bool(const std::string&)>& on_data) {
    for (std::size_t i = 0; i < size; ++i) {
        if (data[i] != '\n') {
            line_ += data[i];
            continue;
        }
        if (!line_.empty() && line_.back() == '\r')
            line_.pop_back();
        if (line_.empty()) {
            if (has_data_) {
                const std::string event = std::move(data_);
                data_.clear();
                has_data_ = false;
                if (!on_data(event))
                    return false;
            }
            continue;
        }
        if (line_.rfind("data:", 0) == 0) {
            if (has_data_)
                data_ += '\n';
            data_.append(line_, line_.size() > 5 && line_[5] == ' ' ? 6 : 5, std::string::npos);
            has_data_ = true;
        }
        line_.clear();
    }
    return true;
}

// ── Requests ─────────────────────────────────────────────────────────────────

struct RuntimeClient::Impl {
    Endpoint endpoint;

    json send(const std::string& method, const std::string& path, const std::string& body, const std::string& type,
              const std::function<bool()>& stopped = {}) const {
        if (!endpoint.https_base.empty()) {
            auto reply = https_request(endpoint, method, path, body, type, stopped);
            if (reply.status < 200 || reply.status >= 300)
                refuse(reply.status, reply.body);
            if (reply.body.empty())
                return {};
            auto parsed = json::parse(reply.body, nullptr, false);
            if (parsed.is_discarded())
                throw RuntimeError(reply.status, "The runtime sent an unreadable answer");
            return parsed;
        }
        httplib::Request request;
        request.method = method;
        request.path = path;
        request.headers = headers(endpoint);
        if (method != "GET" && method != "DELETE") {
            request.body = body;
            request.set_header("Content-Type", type);
        }
        // A connection per request keeps concurrent callers independent.
        const auto client = connection(endpoint);
        std::atomic<bool> interrupted{false}, answered{false};
        std::thread watcher;
        if (stopped) {
            client->set_read_timeout(std::chrono::hours(24)); // the user decides how long
            watcher = std::thread([&] {
                while (!answered && !stopped())
                    std::this_thread::sleep_for(std::chrono::milliseconds(20));
                if (!answered) {
                    interrupted = true;
                    while (!answered) { // the connection may still be opening
                        client->stop();
                        std::this_thread::sleep_for(std::chrono::milliseconds(20));
                    }
                }
            });
        }
        const auto response = client->send(request);
        answered = true;
        if (watcher.joinable())
            watcher.join();
        if (interrupted && !response)
            throw RuntimeError(0, "Interrupted");
        if (!response)
            throw RuntimeError(0, "Cannot reach the runtime (" + httplib::to_string(response.error()) + ")");
        if (response->status < 200 || response->status >= 300)
            refuse(response->status, response->body);
        if (response->body.empty())
            return {};
        auto parsed = json::parse(response->body, nullptr, false);
        if (parsed.is_discarded())
            throw RuntimeError(response->status, "The runtime sent an unreadable answer");
        return parsed;
    }
};

RuntimeClient::RuntimeClient(Endpoint endpoint)
    : impl_(std::make_unique<Impl>(Impl{std::move(endpoint)})) {}
RuntimeClient::~RuntimeClient() = default;

json RuntimeClient::get(const std::string& path, const Query& query, const std::function<bool()>& stopped) const {
    return impl_->send("GET", with_query(path, query), "", "", stopped);
}
json RuntimeClient::post(const std::string& path, const json& body) const {
    return impl_->send("POST", path, body.dump(-1, ' ', false, json::error_handler_t::replace), "application/json");
}
json RuntimeClient::put(const std::string& path, const json& body) const {
    return impl_->send("PUT", path, body.dump(-1, ' ', false, json::error_handler_t::replace), "application/json");
}
json RuntimeClient::patch(const std::string& path, const json& body) const {
    return impl_->send("PATCH", path, body.dump(-1, ' ', false, json::error_handler_t::replace), "application/json");
}
json RuntimeClient::remove(const std::string& path, const Query& query) const {
    return impl_->send("DELETE", with_query(path, query), "", "");
}
json RuntimeClient::request(const std::string& method, const std::string& path, const json& body,
                            const std::function<bool()>& stopped) const {
    return impl_->send(method, path, body.dump(-1, ' ', false, json::error_handler_t::replace), "application/json", stopped);
}
json RuntimeClient::upload(const std::string& path, const std::string& bytes, const std::string& content_type) const {
    return impl_->send("POST", path, bytes, content_type);
}

// ── Streams ──────────────────────────────────────────────────────────────────

struct RuntimeClient::Stream::Impl {
    std::unique_ptr<httplib::Client> client;
    httplib::Request request;
    Endpoint endpoint;
    std::atomic<bool> stopped{false};
};

RuntimeClient::Stream::Stream(std::unique_ptr<Impl> impl)
    : impl_(std::move(impl)) {}
RuntimeClient::Stream::~Stream() = default;

void RuntimeClient::Stream::stop() {
    impl_->stopped = true;
    if (impl_->client)
        impl_->client->stop();
}

RuntimeClient::Stream::End RuntimeClient::Stream::run(const OnEvent& on_event) {
    if (impl_->stopped)
        return End::Stopped;
    EventParser parser;
    bool done = false, left = false;
    int status = 0;
    std::string refusal;
    auto request = impl_->request;
    request.response_handler = [&](const httplib::Response& response) {
        status = response.status;
        return !impl_->stopped.load();
    };
    request.content_receiver = [&](const char* data, size_t size, size_t, size_t) {
        if (impl_->stopped)
            return false;
        if (status < 200 || status >= 300) {
            refusal.append(data, size);
            return refusal.size() < 64 * 1024;
        }
        return parser.feed(data, size, [&](const std::string& text) {
            if (text == "[DONE]") {
                done = true;
                return false;
            }
            const auto event = json::parse(text, nullptr, false);
            if (!event.is_discarded() && !on_event(event))
                left = true;
            return !left && !impl_->stopped.load();
        });
    };
    if (!impl_->client) {
        try {
            status = 200;
            const auto reply = https_request(
                impl_->endpoint, request.method, request.path, request.body, request.get_header_value("Content-Type"),
                [&] {
                    return impl_->stopped.load();
                },
                [&](const char* data, size_t size) {
                    return request.content_receiver(data, size, 0, 0);
                });
            if (reply.status < 200 || reply.status >= 300)
                refuse(reply.status, reply.body);
        } catch (const RuntimeError&) {
            if (impl_->stopped)
                return End::Stopped;
            throw;
        }
        if (done)
            return End::Done;
        return left || impl_->stopped ? End::Stopped : End::Lost;
    }
    const auto response = impl_->client->send(request);
    if (status != 0 && (status < 200 || status >= 300))
        refuse(status, refusal);
    if (done)
        return End::Done;
    if (left || impl_->stopped)
        return End::Stopped;
    if (!response && status == 0)
        throw RuntimeError(0, "Cannot reach the runtime (" + httplib::to_string(response.error()) + ")");
    return End::Lost;
}

std::shared_ptr<RuntimeClient::Stream> RuntimeClient::stream(const std::string& path, const Query& query) const {
    auto impl = std::make_unique<Stream::Impl>();
    if (impl_->endpoint.https_base.empty())
        impl->client = connection(impl_->endpoint);
    else
        impl->endpoint = impl_->endpoint;
    impl->request.method = "GET";
    impl->request.path = with_query(path, query);
    impl->request.headers = headers(impl_->endpoint);
    return std::shared_ptr<Stream>(new Stream(std::move(impl)));
}

std::shared_ptr<RuntimeClient::Stream> RuntimeClient::stream_post(const std::string& path, const json& body) const {
    auto stream = this->stream(path);
    stream->impl_->request.method = "POST";
    stream->impl_->request.body = body.dump(-1, ' ', false, json::error_handler_t::replace);
    stream->impl_->request.set_header("Content-Type", "application/json");
    return stream;
}

} // namespace nebula::client
