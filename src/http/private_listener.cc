#include "http/private_listener.hpp"
#include "http/http_server.hpp"
#include "http/security.hpp"

#include <condition_variable>
#include <filesystem>
#include <functional>
#include <mutex>
#include <stdexcept>
#include <system_error>
#include <thread>
#include <unistd.h>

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
    impl_->server.new_task_queue = [] {
        return new ConnectionThreads;
    };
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
