#pragma once

// The saved history of one chat: a JSON list with one message after another.
// It is read one message at a time, and saving writes only what changed: a new
// message costs its own size, not the size of the chat.

#include "platform/fs.hpp"
#include "util/json.hpp"

#include <cstdint>
#include <functional>
#include <istream>
#include <optional>
#include <string>
#include <vector>

namespace nebula::history {

// Calls `message(start, text)` for each object of the list in `input`, one at
// a time. Returns where the list ends, or nothing if it is anything else; the
// messages before the damage were then still reported.
std::optional<std::uint64_t> each_message(std::istream& input, const std::function<bool(std::uint64_t, const std::string&)>& message);

// Identifies one state of the file. Every save gives it a new one.
std::string revision(const platform::FileStamp& stamp);

// Stands in for a message that was left on disk, so the ones after it keep
// their positions. It is never written: saving keeps the message it stands for.
nebula::Json omitted_message();
bool is_omitted(const nebula::Json& message);

// What the file holds, enough to tell which messages a save changes. It is
// only a shortcut: one that does not match the file any more is rebuilt.
struct Cursor {
    bool known = false;
    bool complete = false; // False when the file ends in a save that was cut short.
    bool backed_up = false;
    platform::FileStamp stamp;
    std::vector<std::uint64_t> starts; // Where each message starts
    std::vector<std::uint64_t> ends;   // and ends.
    std::vector<std::uint64_t> hashes; // Of each message's text.
    // Messages before this one are only replaced by swapping the whole file.
    std::size_t settled = 0;
};

// Reads the file, holding one message at a time, up to its end or its first
// damaged message.
Cursor scan(const std::string& path, const std::function<void(std::size_t position, const std::string& text)>& message = {});

// Makes the file hold `messages`. Throws when it cannot, leaving every message
// that was not being replaced in the file.
void write(const std::string& path, const nebula::Json& messages, Cursor& cursor);

// The whole history, or as much as can be recovered of a damaged one.
nebula::Json read(const std::string& path);

// The last `count` messages.
nebula::Json read_last(const std::string& path, std::size_t count);

} // namespace nebula::history
