#pragma once

#include "remote/event.hpp"
#include "util/json.hpp"
#include <optional>
#include <string>
#include <vector>

// SSE stream parser.
//
// Expected wire format — one JSON event per SSE data line:
//   data: {"type":"text",     "content":"..."}
//   data: {"type":"thinking", "content":"..."}
//   data: {"type":"tool",     "name":"...", "args":{...}}
//   data: {"type":"error",    "message":"..."}
//   data: {"type":"end"}
//   data: [DONE]
//
// Empty lines and lines starting with ':' (SSE comments) are ignored.
// Each call to feed() may return zero or more events depending on how many
// complete lines arrived in the chunk.

class StreamParser {
    std::string line_buf;
    bool done_sent = false;

    std::vector<Event> process_line(const std::string& line);

public:
    std::vector<Event> feed(const std::string& chunk);

    // Call after the connection closes. Flushes any unterminated line and
    // emits Done if the stream ended without an explicit [DONE].
    std::vector<Event> finalize();
};
