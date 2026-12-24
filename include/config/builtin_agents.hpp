#pragma once
#include "config/agent_md.hpp"
AgentDef bundled_configurer();
// Built-in Default profile; .nubols/agents/default.md replaces it as a whole.
AgentDef bundled_default();
const char* bundled_default_markdown();

/// What Nubols tells every agent that does not replace it, with {{date}} and {{model}} to fill in.
const char* bundled_instructions();
