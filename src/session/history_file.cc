#include "session/history_file.hpp"

#include "util/allocator.hpp"
#include "util/json_io.hpp"

#include <algorithm>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <stdexcept>

namespace nebula::history {
namespace {

using Sink = std::function<bool(const char*, std::size_t)>;

bool is_thinking(const Json& message) {
    return message.is_object() && message.value("role", "") == "thinking";
}

// Whether a message's text may say so, without parsing it.
bool may_be_thinking(const std::string& text) {
    return text.find("\"thinking\"") != std::string::npos;
}

std::uint64_t hash_of(const std::string& text) {
    return std::hash<std::string>{}(text);
}

// The message as it stands inside the list. Line breaks in a value are
// escaped, so every one found here is layout.
std::string text_of(const Json& message) {
    const std::string flat = message.dump(2, ' ', false, Json::error_handler_t::replace);
    std::string text;
    text.reserve(flat.size() + flat.size() / 16);
    std::size_t from = 0;
    for (std::size_t line; (line = flat.find('\n', from)) != std::string::npos; from = line + 1)
        text.append(flat, from, line + 1 - from).append("  ");
    return text.append(flat, from, std::string::npos);
}

bool copy_start(const std::string& path, std::uint64_t size, const Sink& sink) {
    std::ifstream input(path, std::ios::binary);
    std::vector<char> buffer(256 * 1024);
    while (size > 0) {
        const auto part = static_cast<std::streamsize>(std::min<std::uint64_t>(size, buffer.size()));
        if (!input.read(buffer.data(), part) || !sink(buffer.data(), static_cast<std::size_t>(part)))
            return false;
        size -= static_cast<std::uint64_t>(part);
    }
    return true;
}

} // namespace

std::optional<std::uint64_t> each_message(std::istream& input, const std::function<bool(std::uint64_t, const std::string&)>& message) {
    enum class Expect { list, first, value, separator, end } expect = Expect::list;
    std::string buffer(256 * 1024, '\0');
    std::string text;
    std::uint64_t base = 0, start = 0, list_end = 0;
    std::size_t depth = 0;
    bool quoted = false, escaped = false;
    while (input.read(buffer.data(), static_cast<std::streamsize>(buffer.size())), input.gcount() > 0) {
        const auto size = static_cast<std::size_t>(input.gcount());
        std::size_t from = 0; // Where the current message starts in this buffer
        for (std::size_t i = 0; i < size; ++i) {
            const char ch = buffer[i];
            if (quoted) {
                if (escaped)
                    escaped = false;
                else if (ch == '\\')
                    escaped = true;
                else if (ch == '"')
                    quoted = false;
                continue;
            }
            if (depth) {
                if (ch == '"')
                    quoted = true;
                else if (ch == '{' || ch == '[')
                    ++depth;
                else if ((ch == '}' || ch == ']') && --depth == 0) {
                    text.append(buffer, from, i + 1 - from);
                    if (!message(start, text))
                        return std::nullopt;
                    text.clear();
                    expect = Expect::separator;
                }
                continue;
            }
            if (ch == ' ' || ch == '\n' || ch == '\r' || ch == '\t')
                continue;
            if (ch == '[' && expect == Expect::list)
                expect = Expect::first;
            else if (ch == '{' && (expect == Expect::first || expect == Expect::value)) {
                depth = 1;
                start = base + i;
                from = i;
            } else if (ch == ',' && expect == Expect::separator)
                expect = Expect::value;
            else if (ch == ']' && (expect == Expect::first || expect == Expect::separator)) {
                expect = Expect::end;
                list_end = base + i;
            } else
                return std::nullopt;
        }
        if (depth)
            text.append(buffer, from, size - from);
        base += size;
    }
    if (input.bad() || expect != Expect::end)
        return std::nullopt;
    return list_end;
}

std::string revision(const platform::FileStamp& stamp) {
    static const char digits[] = "0123456789abcdef";
    std::string out;
    for (const std::uint64_t part :
         {stamp.ino, stamp.size, static_cast<std::uint64_t>(stamp.mtime_sec), static_cast<std::uint64_t>(stamp.mtime_nsec)}) {
        if (!out.empty())
            out += '-';
        for (int shift = 60; shift >= 0; shift -= 4)
            if (part >> shift || shift == 0)
                out += digits[(part >> shift) & 15];
    }
    return out;
}

Json omitted_message() {
    return {{"role", "omitted"}};
}

bool is_omitted(const Json& message) {
    return message.is_object() && message.size() == 1 && message.value("role", "") == "omitted";
}

Cursor scan(const std::string& path, const std::function<void(std::size_t, const std::string&)>& message) {
    Cursor cursor;
    if (!platform::stat_file_stamp(path, cursor.stamp))
        return cursor;
    if (cursor.stamp.size >= 1024 * 1024)
        nebula::note_heavy_load();
    std::ifstream input(path, std::ios::binary);
    if (!input)
        throw std::runtime_error("Cannot read chat history");
    const auto end = each_message(input, [&](std::uint64_t start, const std::string& text) {
        if (!Json::valid(std::string(text)))
            return false;
        if (may_be_thinking(text) && is_thinking(Json::parse(text, nullptr, false)))
            return true;
        if (message)
            message(cursor.ends.size(), text);
        cursor.starts.push_back(start);
        cursor.ends.push_back(start + text.size());
        cursor.hashes.push_back(hash_of(text));
        return true;
    });
    cursor.known = true;
    cursor.complete = end.has_value();
    cursor.settled = cursor.ends.size();
    return cursor;
}

void write(const std::string& path, const Json& messages, Cursor& cursor) {
    platform::FileStamp before;
    const bool exists = platform::stat_file_stamp(path, before);
    if (!exists)
        cursor = {};
    else if (!cursor.known || !(cursor.stamp == before))
        cursor = scan(path);
    const std::size_t saved = cursor.ends.size();

    std::ifstream input;
    const auto saved_text = [&](std::size_t position) {
        if (!input.is_open())
            input.open(path, std::ios::binary);
        std::string text(static_cast<std::size_t>(cursor.ends[position] - cursor.starts[position]), '\0');
        input.seekg(static_cast<std::streamoff>(cursor.starts[position]));
        if (!input.read(text.data(), static_cast<std::streamsize>(text.size())))
            throw std::runtime_error("Cannot read chat history");
        return text;
    };
    std::vector<const Json*> kept;
    std::size_t first = 0; // The first message that differs from the file.
    if (messages.is_array())
        for (const auto& message : messages) {
            if (is_thinking(message))
                continue;
            const std::size_t position = kept.size();
            kept.push_back(&message);
            if (is_omitted(message) && position >= saved)
                throw std::runtime_error("Cannot save chat history: an earlier message is not in its file");
            if (first != position || position >= saved)
                continue;
            if (is_omitted(message)) {
                ++first;
                continue;
            }
            const auto hash = hash_of(text_of(message));
            // Another program may lay out or escape the same message differently.
            if (hash == cursor.hashes[position] || Json::parse(saved_text(position), nullptr, false) == message) {
                cursor.hashes[position] = hash;
                ++first;
            }
        }
    if (exists && cursor.complete && first == saved && first == kept.size())
        return;

    // Readers of a damaged file fall back to this copy.
    std::error_code error;
    if (exists && cursor.complete && !cursor.backed_up)
        std::filesystem::copy_file(path, path + ".bak", std::filesystem::copy_options::overwrite_existing, error);

    const std::uint64_t start = first ? cursor.ends[first - 1] : 0;
    // Only a reply still being written is replaced where it stands: whatever
    // else changes, the old file stays until the new one is complete.
    // What was left on disk after that point has to be read from it, too.
    const bool in_place = first > 0 && first >= std::min(saved, cursor.settled) &&
                          std::none_of(kept.begin() + static_cast<std::ptrdiff_t>(first), kept.end(), [](const Json* message) {
                              return is_omitted(*message);
                          });
    Cursor next = cursor;
    next.starts.resize(first);
    next.ends.resize(first);
    next.hashes.resize(first);
    next.settled = std::min(next.settled, first);
    const auto write_rest = [&](const Sink& sink) {
        std::uint64_t offset = start;
        const auto put = [&](const std::string& text) {
            offset += text.size();
            return sink(text.data(), text.size());
        };
        if (kept.empty())
            return put("[]\n");
        for (std::size_t position = first; position < kept.size(); ++position) {
            const std::string text = is_omitted(*kept[position]) ? saved_text(position) : text_of(*kept[position]);
            if (!put(position ? ",\n  " : "[\n  "))
                return false;
            next.starts.push_back(offset);
            if (!put(text))
                return false;
            next.ends.push_back(offset);
            next.hashes.push_back(hash_of(text));
            if (kept[position]->is_object() && kept[position]->value("role", "") == "user")
                next.settled = position + 1;
        }
        return put("\n]\n");
    };
    cursor.known = false;
    bool written = false;
    if (in_place) {
        input.close();
        written = platform::rewrite_file_end(path, start, write_rest);
        if (!written) // Most likely a full disk: close the list again.
            platform::rewrite_file_end(path, start, [](const Sink& sink) {
                return sink("\n]\n", 3);
            });
    } else
        written = platform::atomic_write_file(
            path,
            [&](const Sink& sink) {
                const bool copied = copy_start(path, start, sink) && write_rest(sink);
                input.close(); // Windows does not replace a file that is being read.
                return copied;
            },
            0600);
    if (!written || !platform::stat_file_stamp(path, next.stamp))
        throw std::runtime_error("Failed to save chat history");
    // Two saves within one tick of the clock must not look the same.
    for (int step = 1; exists && next.stamp == before && step < 5; ++step) {
        std::filesystem::last_write_time(path, std::filesystem::last_write_time(path, error) + std::chrono::milliseconds(step), error);
        platform::stat_file_stamp(path, next.stamp);
    }
    next.known = next.complete = next.backed_up = true;
    cursor = std::move(next);
}

Json read(const std::string& path) {
    std::error_code error;
    if (!std::filesystem::exists(path, error))
        return Json::array();
    if (std::filesystem::file_size(path, error) >= 1024 * 1024 && !error)
        nebula::note_heavy_load();
    const auto parse = [](const std::string& from) {
        std::ifstream input(from, std::ios::binary);
        Json messages = input ? Json::parse(input, nullptr, false) : Json();
        return messages.is_array() ? messages : Json();
    };
    Json messages = parse(path);
    if (messages.is_null()) {
        messages = Json::array();
        scan(path, [&](std::size_t, const std::string& text) {
            messages.push_back(Json::parse(text));
        });
        // A save cut short leaves everything before it, more than the copy
        // has. Damage further back may leave less.
        Json copy = parse(path + ".bak");
        const bool use_copy = copy.is_array() && copy.size() > messages.size();
        if (use_copy)
            messages = std::move(copy);
        nebula::json_io::report_damage("damaged history in " + path + "; recovered " + std::to_string(messages.size()) +
                                       " messages from " + (use_copy ? path + ".bak" : "it"));
    }
    auto& items = messages.get_ref<Json::array_t&>();
    items.erase(std::remove_if(items.begin(), items.end(), is_thinking), items.end());
    return messages;
}

Json read_last(const std::string& path, std::size_t count) {
    std::vector<std::string> texts(count);
    std::size_t total = 0;
    if (count > 0 && scan(path, [&](std::size_t position, const std::string& text) {
                         texts[position % count] = text;
                         total = position + 1;
                     }).complete) {
        Json messages = Json::array();
        for (std::size_t i = total > count ? total - count : 0; i < total; ++i)
            messages.push_back(Json::parse(texts[i % count]));
        return messages;
    }
    Json messages = read(path);
    if (messages.size() > count)
        messages.erase(messages.begin(), messages.end() - static_cast<std::ptrdiff_t>(count));
    return messages;
}

} // namespace nebula::history
