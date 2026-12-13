#pragma once

#include "json.hpp"

#include <memory>
#include <string>
#include <vector>

using json = nlohmann::json;

struct SessionValueExplanation {
    std::string value;
    std::string source;
};

struct SessionExplanation {
    std::string chat;
    bool live = false;

    SessionValueExplanation provider;
    SessionValueExplanation url;
    SessionValueExplanation model;
    SessionValueExplanation reasoning_effort;
    std::string security_mode = "default";
    std::string workspace_root;
    std::string cwd;
    long long cwd_updated_at_ms = 0;

    std::string agent;
    std::string agent_source;
    bool has_agent = false;

    bool has_skill_filter = false;
    bool has_mcp_filter = false;
    std::vector<std::string> selected_skills;
    std::vector<std::string> selected_mcps;

    std::string kind;
    std::string parent_chat;
    std::string purpose;
    std::string status;
    bool terminal = false;
    bool hooks_paused = false;

    std::size_t tools_count = 0;
};

struct SessionExplainBatch;

SessionExplanation explain_session(const std::string& chat_name, bool include_tools = true,
                                   SessionExplainBatch* batch = nullptr);
json session_explanation_json(const SessionExplanation& explanation);

std::shared_ptr<SessionExplainBatch> make_session_explain_batch();
