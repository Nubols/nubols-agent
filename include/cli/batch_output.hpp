#pragma once
#include "cli/options.hpp"
#include "util/json.hpp"
#include <mutex>
#include <string>

using json = nebula::Json;

// Batch presentation only. Runtime services still own execution and usage.
class BatchOutput {
public:
    explicit BatchOutput(BatchOutputFormat format)
        : format_(format) {}
    void session(const std::string& id, const std::string& path);
    void text(const std::string& text);
    void separator();
    void event(const std::string& type, json fields = json::object());
    void error(const std::string& message, const std::string& code = "runtime_error");
    void permission(const std::string& question, bool denial);
    bool tool_result(const std::string& name, const json& result, const std::string& source = "");
    bool finish(int exit_code, const json& usage, const std::string& reason = "");

private:
    void emit(json value);
    BatchOutputFormat format_;
    std::mutex mutex_;
    std::string session_id_, session_path_, text_;
    json errors_ = json::array(), tool_errors_ = json::array(), permissions_ = json::array();
    unsigned long sequence_ = 0;
    bool finished_ = false;
};
