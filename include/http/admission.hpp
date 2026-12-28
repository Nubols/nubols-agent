#pragma once
#include "httplib.h"
#include "util/debug_log.hpp"

#include <condition_variable>
#include <memory>
#include <mutex>

namespace nebula::http {
inline thread_local bool rejecting_request = false;

inline void overload_response(httplib::Response& res) {
    res.status = 503;
    res.set_header("Retry-After", "1");
    res.set_header("Connection", "close");
    res.set_content(R"({"error":"runtime_overloaded","retry_after_seconds":1})", "application/json");
    nebula::debug::write("http.overloaded");
}

class StreamSlots : public std::enable_shared_from_this<StreamSlots> {
public:
    explicit StreamSlots(size_t capacity)
        : capacity_(capacity) {}
    std::shared_ptr<void> acquire(httplib::Response& res) {
        auto count = used_.load();
        while (count < capacity_) {
            if (used_.compare_exchange_weak(count, count + 1))
                return std::shared_ptr<void>(new char, [owner = shared_from_this()](void* ptr) {
                    delete static_cast<char*>(ptr);
                    owner->used_.fetch_sub(1);
                });
        }
        overload_response(res);
        return {};
    }

private:
    const size_t capacity_;
    std::atomic<size_t> used_{0};
};

// The normal pool keeps its existing thread count. A single extra worker
// parses overflow requests and returns HTTP 503 without invoking route logic.
// Both queues are bounded; when the rejection lane fills, accept() is paced
// by that lane instead of dropping an already accepted socket with a reset.
class AdmissionQueue final : public httplib::TaskQueue {
    struct State {
        std::mutex mtx;
        std::condition_variable cv;
        size_t normal = 0, overflow = 0;
        bool stopping = false;
    };
    struct Release {
        std::shared_ptr<State> state;
        bool overflow;
        ~Release() {
            std::lock_guard<std::mutex> lock(state->mtx);
            --(overflow ? state->overflow : state->normal);
            state->cv.notify_all();
        }
    };

public:
    AdmissionQueue(size_t base, size_t maximum, size_t capacity = 256, size_t overflow_capacity = 32)
        : normal_(base, maximum)
        , overflow_(1)
        , capacity_(capacity)
        , overflow_capacity_(overflow_capacity) {}

    bool enqueue(std::function<void()> fn) override {
        auto state = state_;
        std::unique_lock<std::mutex> lock(state->mtx);
        if (state->stopping)
            return false;
        const bool overflow = state->normal >= capacity_;
        if (overflow) {
            state->cv.wait(lock, [&] {
                return state->stopping || state->overflow < overflow_capacity_;
            });
            if (state->stopping)
                return false;
            ++state->overflow;
        } else {
            ++state->normal;
        }
        lock.unlock();
        auto job = [state, overflow, fn = std::move(fn)] {
            Release release{state, overflow};
            rejecting_request = overflow;
            fn();
            rejecting_request = false;
        };
        if ((overflow ? overflow_ : normal_).enqueue(std::move(job)))
            return true;
        Release release{state, overflow};
        return false;
    }

    void shutdown() override {
        {
            std::lock_guard<std::mutex> lock(state_->mtx);
            state_->stopping = true;
            state_->cv.notify_all();
        }
        normal_.shutdown();
        overflow_.shutdown();
    }

private:
    httplib::ThreadPool normal_, overflow_;
    size_t capacity_, overflow_capacity_;
    std::shared_ptr<State> state_ = std::make_shared<State>();
};

inline void install_admission(httplib::Server& server, size_t base = CPPHTTPLIB_THREAD_POOL_COUNT,
                              size_t maximum = CPPHTTPLIB_THREAD_POOL_MAX_COUNT, size_t capacity = 256, size_t overflow_capacity = 32,
                              httplib::Server::HandlerWithResponse admitted = {}) {
    server.new_task_queue = [=] {
        return new AdmissionQueue(base, maximum, capacity, overflow_capacity);
    };
    // httplib invokes this after reading the request body. This avoids closing
    // a socket with unread POST data (which can turn a response into TCP RST).
    // It keeps one such handler, so `admitted` is the caller's.
    server.set_pre_request_handler([admitted = std::move(admitted)](const httplib::Request& req, httplib::Response& res) {
        if (!rejecting_request)
            return admitted ? admitted(req, res) : httplib::Server::HandlerResponse::Unhandled;
        overload_response(res);
        return httplib::Server::HandlerResponse::Handled;
    });
    server.set_error_logger([](const httplib::Error& error, const httplib::Request* req) {
        nebula::debug::write("http.transport_error", {{"error", httplib::to_string(error)}, {"method", req ? req->method : ""}});
    });
}
} // namespace nebula::http
