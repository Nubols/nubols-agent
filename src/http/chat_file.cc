#include "http/chat_file.hpp"

#include "http/message_view.hpp"
#include "util/crypto.hpp"

#include <algorithm>
#include <fstream>
#include <functional>
#include <future>

namespace nebula::http {
namespace {

// Calls `message(start, text)` for each object of the list in `input`, one at
// a time. Returns where the list ends, or nothing if it is anything else.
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

bool starts_turn(const Json& message) {
    return message.value("role", "") == "user" && !message.value("steered", false);
}

// Whether the API view shows a message that nothing precedes.
bool shown_alone(const Json& message) {
    const std::string role = message.value("role", "");
    if (role == "event")
        return !collapse_messages_for_api(Json::array({message})).empty();
    return role == "user" || role == "assistant" || role == "tool_use" || role == "command";
}

// Only what the outline needs from a message. Its previews are far shorter
// than kEnough; a command is recognised by its whole text.
Json outline_source(Json& message) {
    constexpr std::size_t kEnough = 1024;
    Json out = Json::object();
    const std::string role = message.value("role", "");
    const auto keep = [&](std::initializer_list<const char*> names) {
        for (const char* name : names)
            if (const auto field = message.find(name); field != message.end())
                out[name] = std::move(*field);
    };
    if (role == "user" || role == "assistant") {
        keep({"content", "display_content", "steered"});
        for (const char* name : {"content", "display_content"}) {
            const auto field = out.find(name);
            if (field == out.end() || !field->is_string())
                continue;
            auto& text = field->get_ref<std::string&>();
            if (text.size() > kEnough && text[0] != '/') {
                text.resize(kEnough);
                text.shrink_to_fit();
            }
        }
    } else if (role == "event")
        keep({"silent", "hook", "passive", "change_id"});
    out["role"] = role;
    return out;
}

std::string hex(const std::array<unsigned char, nebula::util::kSha256DigestLength>& digest) {
    static const char digits[] = "0123456789abcdef";
    std::string out;
    for (const unsigned char byte : digest) {
        out += digits[byte >> 4];
        out += digits[byte & 15];
    }
    return out;
}

bool unchanged(const std::string& path, const platform::FileStamp& stamp) {
    platform::FileStamp now;
    return platform::stat_file_stamp(path, now) && now == stamp;
}

} // namespace

std::optional<ChatFileIndex> index_chat_file(const std::string& path, Json* outline) {
    ChatFileIndex index;
    if (!platform::stat_file_stamp(path, index.stamp))
        return std::nullopt;
    // Saving replaces the file, so an open one never changes underneath.
    std::ifstream input(path, std::ios::binary);
    if (!input)
        return std::nullopt;
    auto digest = std::async(std::launch::async, [&path] {
        return nebula::util::sha256_file(path);
    });
    if (outline)
        *outline = Json::array();
    bool any_visible = false;
    // A turn's view does not depend on earlier ones: outline each on its own.
    Json turn = Json::array();
    std::size_t turn_start = 0;
    const auto finish_turn = [&] {
        if (outline && !turn.empty())
            for (auto& entry : outline_of_api_messages(collapse_messages_for_api(turn))) {
                entry["index"] = entry["index"].get<std::size_t>() + turn_start;
                outline->push_back(std::move(entry));
            }
        turn = Json::array();
    };
    try {
        const auto end = each_message(input, [&](std::uint64_t start, const std::string& text) {
            Json message = Json::parse(text, nullptr, false);
            if (!message.is_object())
                return false;
            if (message.value("role", "") == "thinking")
                return true;
            const std::size_t position = index.offsets.size();
            index.offsets.push_back(start);
            if (!any_visible && shown_alone(message)) {
                any_visible = true;
                index.first_visible = position;
            }
            if (starts_turn(message)) {
                finish_turn();
                turn_start = position;
                index.turns.push_back(position);
            }
            if (outline)
                turn.push_back(outline_source(message));
            return true;
        });
        const auto hash = digest.get();
        if (!end || !hash || !unchanged(path, index.stamp))
            return std::nullopt;
        finish_turn();
        if (!any_visible)
            index.first_visible = index.offsets.size();
        index.offsets.push_back(*end);
        index.offsets.shrink_to_fit();
        index.turns.shrink_to_fit();
        index.revision = hex(*hash);
    } catch (const Json::exception&) {
        return std::nullopt;
    }
    return index;
}

std::optional<Json> read_chat_page(const std::string& path, const ChatFileIndex& index, std::size_t limit, long long before) {
    std::ifstream input(path, std::ios::binary);
    if (!input || !unchanged(path, index.stamp))
        return std::nullopt;
    const std::size_t count = index.offsets.size() - 1;
    const std::size_t stop = before < 0 ? count : static_cast<std::size_t>(std::min<unsigned long long>(count, before));
    // Whole turns, last one first, until they fill the page. The turn that
    // `before` falls in is read to its end: its tools may continue past it.
    auto next = std::lower_bound(index.turns.begin(), index.turns.end(), stop);
    std::size_t end = next == index.turns.end() ? count : *next;
    std::size_t start = end, found = 0;
    std::vector<Json> parts;
    try {
        while (start > 0 && found < limit) {
            const std::size_t from = next == index.turns.begin() ? 0 : *--next;
            std::string text(static_cast<std::size_t>(index.offsets[end] - index.offsets[from]) + 1, '[');
            input.seekg(static_cast<std::streamoff>(index.offsets[from]));
            if (!input.read(text.data() + 1, static_cast<std::streamsize>(text.size() - 1)))
                return std::nullopt;
            text.resize(text.find_last_not_of(" \r\n\t,") + 1);
            text += ']';
            Json raw = Json::parse(text, nullptr, false);
            if (!raw.is_array())
                return std::nullopt;
            auto& messages = raw.get_ref<Json::array_t&>();
            messages.erase(std::remove_if(messages.begin(), messages.end(),
                                          [](const Json& message) {
                                              return message.value("role", "") == "thinking";
                                          }),
                           messages.end());
            if (messages.size() != end - from)
                return std::nullopt;
            Json view = collapse_messages_for_api(raw);
            for (auto& message : view) {
                for (const char* key : {"history_start_index", "history_end_index"})
                    message[key] = message[key].get<std::size_t>() + from;
                found += before < 0 || message["history_start_index"].get<long long>() < before;
            }
            parts.push_back(std::move(view));
            start = end = from;
        }
    } catch (const Json::exception&) {
        return std::nullopt;
    }
    Json view = Json::array();
    for (auto part = parts.rbegin(); part != parts.rend(); ++part)
        for (auto& message : *part)
            view.push_back(std::move(message));
    Json page = page_of_api_messages(view, limit, before);
    if (index.first_visible < start)
        page["has_more"] = true;
    return page;
}

std::shared_ptr<const ChatFileIndex> ChatIndexCache::get(const std::string& path) {
    const std::lock_guard<std::mutex> lock(mutex_);
    for (auto entry = entries_.begin(); entry != entries_.end(); ++entry) {
        if (entry->first != path)
            continue;
        if (!unchanged(path, entry->second->stamp)) {
            entries_.erase(entry);
            return nullptr;
        }
        entries_.splice(entries_.begin(), entries_, entry);
        return entries_.front().second;
    }
    return nullptr;
}

void ChatIndexCache::put(const std::string& path, std::shared_ptr<const ChatFileIndex> index) {
    const std::lock_guard<std::mutex> lock(mutex_);
    entries_.remove_if([&](const auto& entry) {
        return entry.first == path;
    });
    entries_.emplace_front(path, std::move(index));
    if (entries_.size() > kMaxChats)
        entries_.pop_back();
}

} // namespace nebula::http
