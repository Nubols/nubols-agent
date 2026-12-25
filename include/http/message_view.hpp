#pragma once

#include "util/json.hpp"

using json = nebula::Json;

// Converts stored chat messages into the HTTP API view by folding tool_use /
// tool_result records into assistant tool_calls.
// `hide_thinking` (/config "Hide thinking") leaves the model's thinking out.
json collapse_messages_for_api(const json& raw, bool hide_thinking = false);

// A display transcript retains storage indices, including positions occupied
// by hidden events, without returning provider continuation or prompt state.
json transcript_for_api(const json& raw, bool hide_thinking);

// Each prompt (steered messages aside) with the start of its answer, from collapse_messages_for_api's view.
json outline_of_api_messages(const json& view);

// One page of an API view (see collapse_messages_for_api): the last `limit`
// messages that start before history index `before` (all of them when
// `before` is negative). The page widens back to its turn's user message so
// it never starts mid-turn. Returns {messages, has_more, first_index}, where
// first_index is the history index of the page's first message (the next
// page's `before`).
// With `after`, nothing from before that index.
json page_of_api_messages(const json& view, size_t limit, long long before = -1, long long after = -1);
