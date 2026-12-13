#pragma once

#include <functional>
#include <string>

namespace nebula::client {
struct Endpoint;

struct HttpsReply {
    int status = 0;
    std::string body;
    bool complete = false;
};

using Receiver = std::function<bool(const char*, size_t)>;
// An empty receiver collects the response. HTTP errors are always collected.
HttpsReply https_request(const Endpoint& endpoint, const std::string& method, const std::string& path, const std::string& body,
                         const std::string& type, const std::function<bool()>& stopped, const Receiver& receive = {});
} // namespace nebula::client
