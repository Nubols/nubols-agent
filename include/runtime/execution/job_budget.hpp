#pragma once
#include "util/json.hpp"
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <map>
#include <memory>
#include <mutex>
#include <thread>

// One invocation budget, explicitly inherited by delegated work. No session
// storage or rendering; adapters own the summary and terminal status.
class JobBudget {
public:
    // max_cost is estimated API dollars for the whole job; 0 disables it.
    JobBudget(int seconds, int requests, std::atomic<bool>& root_stop, double max_cost = 0)
        : root_stop_(root_stop)
        , max_requests_(requests)
        , max_cost_(max_cost)
        , deadline_(std::chrono::steady_clock::now() + std::chrono::seconds(seconds)) {
        worker_ = std::thread([this] {
            std::unique_lock<std::mutex> lock(mutex_);
            while (!done_) {
                if (!root_stop_.load() && std::chrono::steady_clock::now() >= deadline_)
                    stop_locked("time_budget");
                if (root_stop_.load())
                    for (const auto& stop : stops_)
                        stop.first->store(true);
                cv_.wait_for(lock, std::chrono::milliseconds(20), [this] {
                    return done_;
                });
            }
        });
    }
    ~JobBudget() {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            done_ = true;
        }
        cv_.notify_all();
        worker_.join();
    }
    JobBudget(const JobBudget&) = delete;
    JobBudget& operator=(const JobBudget&) = delete;
    bool reserve_request() {
        std::lock_guard<std::mutex> lock(mutex_);
        if (!root_stop_.load() && std::chrono::steady_clock::now() >= deadline_)
            stop_locked("time_budget");
        if (root_stop_.load())
            return false;
        if (requests_ >= max_requests_) {
            stop_locked("request_budget");
            return false;
        }
        if (max_cost_ > 0 && cost_ >= max_cost_) {
            stop_locked("cost_budget");
            return false;
        }
        ++requests_;
        return true;
    }
    // A reserved step that turned out to make no model request of its own.
    void release_request() {
        std::lock_guard<std::mutex> lock(mutex_);
        if (requests_ > 0)
            --requests_;
    }
    std::string reason() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return reason_;
    }
    void attach(std::atomic<bool>* stop) {
        std::lock_guard<std::mutex> lock(mutex_);
        ++stops_[stop];
        if (root_stop_.load())
            stop->store(true);
    }
    void detach(std::atomic<bool>* stop) {
        std::lock_guard<std::mutex> lock(mutex_);
        if (--stops_.at(stop) == 0)
            stops_.erase(stop);
    }
    void record(const nebula::Json& details) {
        std::lock_guard<std::mutex> lock(mutex_);
        const auto& tokens = details.at("tokens");
        if (tokens.value("measured", false)) {
            ++measured_;
            input_ += tokens.value("input", 0LL);
            output_ += tokens.value("output", 0LL);
            cached_ += tokens.value("cached", 0LL);
            total_ += tokens.value("total", 0LL);
        }
        const auto& price = details.at("price_estimate");
        const auto status = price.value("status", "unknown_pricing");
        if (status == "subscription")
            ++subscription_;
        else if (status == "estimated_api_cost") {
            ++priced_;
            cost_ += price.at("amount").get<double>();
        }
    }
    nebula::Json summary() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return {{"requests", requests_},
                {"measured_requests", measured_},
                {"missing_usage_requests", requests_ - measured_},
                {"tokens", total_},
                {"input", input_},
                {"output", output_},
                {"cached", cached_},
                {"estimated_api_cost", cost_},
                {"max_cost", max_cost_},
                {"priced_requests", priced_},
                {"subscription_requests", subscription_},
                {"unknown_pricing_requests", requests_ - priced_ - subscription_}};
    }

private:
    void stop_locked(const std::string& reason) {
        if (reason_.empty())
            reason_ = reason;
        root_stop_.store(true);
        for (const auto& stop : stops_)
            stop.first->store(true);
    }
    std::atomic<bool>& root_stop_;
    int max_requests_, requests_ = 0;
    double max_cost_ = 0;
    std::chrono::steady_clock::time_point deadline_;
    mutable std::mutex mutex_;
    std::condition_variable cv_;
    std::thread worker_;
    bool done_ = false;
    std::string reason_;
    std::map<std::atomic<bool>*, size_t> stops_;
    long long measured_ = 0, total_ = 0, input_ = 0, output_ = 0, cached_ = 0;
    long long priced_ = 0, subscription_ = 0;
    double cost_ = 0;
};

// Keeps borrowed cancellation flags alive in the registry only while their
// owning run is alive; nested compaction may register the same flag.
class JobStopScope {
public:
    JobStopScope(std::shared_ptr<JobBudget> budget, std::atomic<bool>* stop)
        : budget_(std::move(budget))
        , stop_(stop) {
        if (budget_)
            budget_->attach(stop_);
    }
    ~JobStopScope() {
        if (budget_)
            budget_->detach(stop_);
    }
    JobStopScope(const JobStopScope&) = delete;
    JobStopScope& operator=(const JobStopScope&) = delete;

private:
    std::shared_ptr<JobBudget> budget_;
    std::atomic<bool>* stop_;
};
