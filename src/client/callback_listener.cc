#include "client/callback_listener.hpp"
#include "httplib.h"
#include "platform/loopback_port.hpp"

#include <mutex>
#include <stdexcept>
#include <thread>

namespace nebula::client {

struct CallbackListener::Impl {
    httplib::Server server;
    int port = -1;
    std::mutex mutex;
    std::string state;
    std::optional<Answer> answer;
    std::thread thread;

    ~Impl() {
        server.stop();
        if (thread.joinable())
            thread.join();
    }
};

CallbackListener::CallbackListener()
    : impl_(std::make_unique<Impl>()) {
    impl_->server.new_task_queue = [] {
        return new httplib::ThreadPool(1);
    };
    impl_->port = nebula::platform::bind_loopback_port(impl_->server);
    if (impl_->port < 0)
        throw std::runtime_error("Cannot open a port for the login callback");
    impl_->server.Get("/callback", [impl = impl_.get()](const httplib::Request& request, httplib::Response& response) {
        std::lock_guard<std::mutex> lock(impl->mutex);
        if (impl->state.empty() || request.get_param_value("state") != impl->state) {
            response.status = 400;
            response.set_content("Invalid login state.", "text/plain");
            return;
        }
        impl->answer = Answer{request.get_param_value("code"), request.has_param("error")};
        if (impl->answer->refused)
            response.status = 400;
        response.set_content("Return to Nubols.", "text/plain");
    });
    impl_->thread = std::thread([impl = impl_.get()] {
        impl->server.listen_after_bind();
    });
    impl_->server.wait_until_ready(); // a stop() before it listens would be lost
}
CallbackListener::~CallbackListener() = default;

std::string CallbackListener::url() const {
    return "http://127.0.0.1:" + std::to_string(impl_->port) + "/callback";
}

void CallbackListener::expect(const std::string& state) {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    impl_->state = state;
}

std::optional<CallbackListener::Answer> CallbackListener::answer() const {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    return impl_->answer;
}

} // namespace nebula::client
