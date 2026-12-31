#pragma once

#include "http/admission.hpp"
#include "httplib.h"

#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace nebula::http {
class PhoneAccess;
}

struct HttpSecurityConfig {
    std::string bind_address = "127.0.0.1";
    std::string bearer_token;
    std::vector<std::string> allowed_origins;
    // Only the shared local runtime has it: the user's phones, with their own tokens.
    std::shared_ptr<nebula::http::PhoneAccess> phones;
};

// Loads HTTP security settings. When no token is configured, a random token is
// created once in the configured .nubols directory with owner-only permissions.
HttpSecurityConfig load_http_security_config();

// 32 random bytes in hex, or "" when the system has no randomness to give.
std::string random_http_token();

// Per-process bind port override for runtime hosts; does not alter persisted settings.
int load_http_port();

// Returns an error for a configuration that would expose an unauthenticated or
// wildcard-CORS control plane.
std::optional<std::string> http_security_error(const HttpSecurityConfig& config);

// Installs authentication and CORS policy for every route registered on server.
// GET / and GET /health remain public liveness probes; all other requests need
// Authorization: Bearer <token>.
void install_http_security(httplib::Server& server, const HttpSecurityConfig& config);

// What a phone may send, checked once a request's body is read. The server keeps
// one handler for that moment: pass this to install_admission.
httplib::Server::HandlerWithResponse http_message_policy(const HttpSecurityConfig& config,
                                                         std::shared_ptr<nebula::http::StreamSlots> streams);
