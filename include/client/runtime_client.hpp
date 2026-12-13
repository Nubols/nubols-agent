#pragma once

#include "json.hpp"

#include <functional>
#include <initializer_list>
#include <memory>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

// A client of the Runtime API (docs/api.md) for frontends written in C++. It
// knows nothing of the runtime behind it: the same calls reach one in this
// process, in another process, or on another machine.
namespace nebula::client {

struct Endpoint {
    std::string socket_path; // a Unix socket, or else host and port
    std::string host;
    int port = 0;
    std::string token;
    std::string https_base = {};
};

// The runtime refused a request, or did not answer (status 0).
struct RuntimeError : std::runtime_error {
    RuntimeError(int status, const std::string& message, nlohmann::json body = {})
        : std::runtime_error(message)
        , status(status)
        , body(std::move(body)) {}
    int status;
    nlohmann::json body;
};

using Query = std::vector<std::pair<std::string, std::string>>;

// "/chat/a%20b/session" from {"chat", "a b", "session"}.
std::string route(std::initializer_list<std::string> parts);

class RuntimeClient {
public:
    explicit RuntimeClient(Endpoint endpoint);
    ~RuntimeClient();
    RuntimeClient(const RuntimeClient&) = delete;
    RuntimeClient& operator=(const RuntimeClient&) = delete;

    // The response's JSON body (null when it has none). Throws RuntimeError
    // unless the runtime answered with a 2xx status. Safe from any thread.
    nlohmann::json get(const std::string& path, const Query& query = {}, const std::function<bool()>& stopped = {}) const;
    nlohmann::json post(const std::string& path, const nlohmann::json& body = nlohmann::json::object()) const;
    nlohmann::json put(const std::string& path, const nlohmann::json& body) const;
    nlohmann::json patch(const std::string& path, const nlohmann::json& body) const;
    nlohmann::json remove(const std::string& path, const Query& query = {}) const;
    // Like the others, for a request that may wait for a chat's turn to end.
    // When stopped() turns true it disconnects and throws RuntimeError with
    // status 0; the runtime then gives up waiting too.
    nlohmann::json request(const std::string& method, const std::string& path, const nlohmann::json& body,
                           const std::function<bool()>& stopped) const;
    // A file's bytes instead of JSON.
    nlohmann::json upload(const std::string& path, const std::string& bytes, const std::string& content_type) const;

    // One server-sent event stream. The connection opens in run() and closes
    // when the runtime sends [DONE], on_event returns false, or stop() is
    // called from another thread.
    class Stream {
    public:
        ~Stream();
        enum class End { Done, Stopped, Lost };
        using OnEvent = std::function<bool(const nlohmann::json& event)>;
        // Throws RuntimeError when the runtime refuses the request.
        End run(const OnEvent& on_event);
        void stop();

    private:
        friend class RuntimeClient;
        struct Impl;
        explicit Stream(std::unique_ptr<Impl> impl);
        std::unique_ptr<Impl> impl_;
    };
    std::shared_ptr<Stream> stream(const std::string& path, const Query& query = {}) const;
    // A POST whose answer is a stream, such as sending a message.
    std::shared_ptr<Stream> stream_post(const std::string& path, const nlohmann::json& body) const;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

// Splits a server-sent event stream that arrives in arbitrary pieces.
class EventParser {
public:
    // Calls on_data with each event's data; false stops and is returned.
    bool feed(const char* data, std::size_t size, const std::function<bool(const std::string&)>& on_data);

private:
    std::string line_;
    std::string data_;
    bool has_data_ = false;
};

} // namespace nebula::client
