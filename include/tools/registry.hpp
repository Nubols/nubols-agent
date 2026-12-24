#pragma once

#include "runtime/execution/run_context.hpp"
#include "security/security_mode.hpp"
#include "util/json.hpp"
#include <functional>
#include <optional>
#include <shared_mutex>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

using json = nebula::Json;

struct ToolContext {
    std::string session_name;
    std::string run_id;
    std::string tool_call_id;
    std::string workspace_root;
    std::string change_ledger_root;
    std::string working_directory;
    SecurityMode security_mode = SecurityMode::Default;
    std::atomic<bool>* stop_flag = nullptr;
    InputFn input_fn;
    std::shared_ptr<std::atomic<bool>> auto_accept;
    std::function<void(const std::string&)> output_fn;
};

struct Tool {
    using Fn = std::function<json(const json&, const ToolContext&)>;
    using LegacyFn = std::function<json(const json&)>;

    std::string name;
    std::string description;
    json schema;
    Fn fn;
    bool default_enabled = true; // false: an agent must explicitly allow/ask for this tool

    Tool(std::string name_value, std::string description_value, json schema_value, Fn fn_value)
        : name(std::move(name_value))
        , description(std::move(description_value))
        , schema(std::move(schema_value))
        , fn(std::move(fn_value)) {}

    Tool(std::string name_value, std::string description_value, json schema_value, LegacyFn fn_value)
        : Tool(std::move(name_value), std::move(description_value), std::move(schema_value),
               [fn = std::move(fn_value)](const json& args, const ToolContext&) {
                   return fn(args);
               }) {}
};

class ToolRegistry {
public:
    static ToolRegistry& instance();

    void register_tool(Tool tool);
    void remove(const std::string& name);
    void remove_prefix(const std::string& prefix);
    void replace_prefix(const std::string& prefix, std::vector<Tool> tools);
    std::optional<Tool> find(const std::string& name) const;
    json definitions() const;
    bool requires_explicit_enable(const std::string& name) const;

private:
    mutable std::shared_mutex mtx_;
    std::unordered_map<std::string, Tool> tools_;
};

// Compatibility helpers for registration and prompt generation. They do not
// expose the registry's mutable container.
void register_tool(const Tool& tool);
json get_tools_json();

std::string resolve_tool_path(const ToolContext& context, const std::string& path);
