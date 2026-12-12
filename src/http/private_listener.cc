#include "http/private_listener.hpp"
#include "http/http_server.hpp"
#include "http/security.hpp"

#include <filesystem>
#include <stdexcept>
#include <thread>
#include <unistd.h>

namespace nebula::http {

struct PrivateListener::Impl {
    std::filesystem::path directory;
    std::string path, token;
    httplib::Server server;
    std::thread thread;

    ~Impl() {
        server.stop();
        if (thread.joinable())
            thread.join();
        std::error_code ignored;
        std::filesystem::remove_all(directory, ignored);
    }
};

PrivateListener::PrivateListener()
    : impl_(std::make_unique<Impl>()) {
    // Socket paths are limited to about 100 bytes, so not under TMPDIR or the
    // state folder. mkdtemp makes the directory 0700.
    std::string directory = "/tmp/nubols-XXXXXX";
    if (!mkdtemp(directory.data()))
        throw std::runtime_error("Cannot create the private runtime directory");
    impl_->directory = directory;
    impl_->path = directory + "/runtime.sock";
    impl_->token = random_http_token();
    if (impl_->token.empty())
        throw std::runtime_error("Cannot create the private runtime token");
    HttpSecurityConfig security;
    security.bearer_token = impl_->token;
    setup_http_api(impl_->server, security);
    impl_->server.set_address_family(AF_UNIX);
    if (!impl_->server.bind_to_port(impl_->path, 80))
        throw std::runtime_error("Cannot open the private runtime socket");
    impl_->thread = std::thread([impl = impl_.get()] {
        impl->server.listen_after_bind();
    });
    impl_->server.wait_until_ready(); // a stop() before it listens would be lost
}
PrivateListener::~PrivateListener() = default;

const std::string& PrivateListener::socket_path() const {
    return impl_->path;
}
const std::string& PrivateListener::token() const {
    return impl_->token;
}

} // namespace nebula::http
