#include "http/private_listener.hpp"
#include "http/http_server.hpp"
#include "http/security.hpp"
#include "platform/fs.hpp"

#include <condition_variable>
#include <filesystem>
#include <functional>
#include <mutex>
#include <stdexcept>
#include <system_error>
#include <thread>

namespace nebula::http {

namespace {
// A thread per connection, gone with it: the one client keeps a few event
// streams open, which must never hold up its requests, and nothing is left
// waiting in between.
class ConnectionThreads final : public httplib::TaskQueue {
public:
    bool enqueue(std::function<void()> work) override {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            if (stopping_)
                return false;
            ++running_;
        }
        try {
            std::thread([this, work = std::move(work)] {
                work();
                std::lock_guard<std::mutex> lock(mutex_);
                --running_;
                ended_.notify_all();
            }).detach();
        } catch (const std::system_error&) {
            std::lock_guard<std::mutex> lock(mutex_);
            --running_;
            return false;
        }
        return true;
    }
    void shutdown() override {
        std::unique_lock<std::mutex> lock(mutex_);
        stopping_ = true;
        ended_.wait(lock, [this] {
            return running_ == 0;
        });
    }

private:
    std::mutex mutex_;
    std::condition_variable ended_;
    size_t running_ = 0;
    bool stopping_ = false;
};
} // namespace

struct PrivateListener::Impl {
    std::filesystem::path directory;
    std::string path, host, token;
    int port = 0;
    httplib::Server server;
    std::thread thread;

    ~Impl() {
        server.stop();
        if (thread.joinable())
            thread.join();
        if (!directory.empty()) {
            std::error_code ignored;
            std::filesystem::remove_all(directory, ignored);
        }
    }
};

PrivateListener::PrivateListener()
    : impl_(std::make_unique<Impl>()) {
    impl_->token = random_http_token();
    if (impl_->token.empty())
        throw std::runtime_error("Cannot create the private runtime token");
    HttpSecurityConfig security;
    security.bearer_token = impl_->token;
    setup_http_api(impl_->server, security);
    impl_->server.new_task_queue = [] {
        return new ConnectionThreads;
    };

    std::string directory;
    if (const int unix_af = nebula::platform::unix_socket_address_family();
        unix_af != 0 && nebula::platform::create_private_socket_dir(directory)) {
        impl_->directory = directory;
        impl_->path = directory + "/runtime.sock";
        impl_->server.set_address_family(unix_af);
        if (!impl_->server.bind_to_port(impl_->path, 80))
            throw std::runtime_error("Cannot open the private runtime socket");
    } else {
        impl_->host = "127.0.0.1";
        impl_->port = impl_->server.bind_to_any_port(impl_->host);
        if (impl_->port <= 0)
            throw std::runtime_error("Cannot bind the private runtime listener");
    }
    impl_->thread = std::thread([impl = impl_.get()] {
        impl->server.listen_after_bind();
    });
    impl_->server.wait_until_ready(); // a stop() before it listens would be lost
}
PrivateListener::~PrivateListener() = default;

const std::string& PrivateListener::socket_path() const {
    return impl_->path;
}
const std::string& PrivateListener::host() const {
    return impl_->host;
}
int PrivateListener::port() const {
    return impl_->port;
}
const std::string& PrivateListener::token() const {
    return impl_->token;
}

} // namespace nebula::http
