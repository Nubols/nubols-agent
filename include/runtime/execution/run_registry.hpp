#pragma once

#include "util/json.hpp"

#include <atomic>
#include <condition_variable>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <unordered_map>
#include <vector>

using json = nebula::Json;

struct RunInfo {
    std::string run_id;
    std::string chat_name;
    std::string parent_run_id;
    std::string source;
    std::string label;
    std::string status;
    std::string input_prompt;
    std::vector<std::string> input_options;
    long long started_at_ms = 0;
    long long updated_at_ms = 0;
    bool cancellable = false;
};

class RunRegistry {
public:
    static RunRegistry& instance();

    std::string start(const std::string& chat_name, const std::string& source, const std::string& label,
                      const std::string& parent_run_id = "", std::shared_ptr<std::atomic<bool>> cancel = nullptr);

    void set_status(const std::string& run_id, const std::string& status);
    void set_input(const std::string& run_id, const std::string& prompt, const std::vector<std::string>& options);
    void clear_input(const std::string& run_id);
    // Blocks until respond_input, cancel, finish or process shutdown (-1).
    // `announce` runs once the run accepts a response, so an adapter can
    // publish the prompt without losing an immediate reply.
    int request_input(const std::string& run_id, const std::string& prompt, const std::vector<std::string>& options,
                      std::atomic<bool>* cancel = nullptr, const std::function<void()>& announce = {});
    bool respond_input(const std::string& run_id, int choice);
    void finish(const std::string& run_id, const std::string& status);
    bool cancel(const std::string& run_id);

    std::vector<RunInfo> snapshot() const;
    json snapshot_json() const;

private:
    struct Entry {
        RunInfo info;
        std::shared_ptr<std::atomic<bool>> cancel;
        std::mutex input_mtx;
        std::condition_variable input_cv;
        std::optional<int> input_choice;
    };
    mutable std::mutex mtx_;
    std::unordered_map<std::string, std::shared_ptr<Entry>> runs_;
};

class RunScope {
public:
    RunScope(const std::string& chat_name, const std::string& source, const std::string& label, const std::string& parent_run_id = "",
             std::shared_ptr<std::atomic<bool>> cancel = nullptr);
    ~RunScope();

    const std::string& id() const {
        return id_;
    }
    void finish(const std::string& status);

private:
    std::string id_;
    bool finished_ = false;
};
