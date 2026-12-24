#pragma once
#include "util/json.hpp"
#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <variant>

using json = nebula::Json;

// Streaming deltas need a kind and text, not two allocated JSON map entries.
// Other events retain their full structured JSON, including tool identities.
struct SessionEvent {
    // A replay can serve both ordinary subscribers and live viewers.
    enum class Detail { Standard, Live };
    Detail detail;
    enum class Kind { Json, Text, Thinking };
    struct Text {
        std::string content;
    };
    struct Thinking {
        std::string content;
    };
    std::variant<json, Text, Thinking> payload;
    Kind kind() const {
        return static_cast<Kind>(payload.index());
    }
    explicit SessionEvent(json event, Detail level = Detail::Standard)
        : detail(level)
        , payload(std::move(event)) {
        auto& data = std::get<json>(payload);
        if (!data.is_object() || data.size() != 2 || !data.contains("content") || !data["content"].is_string())
            return;
        const auto type = data.value("type", "");
        if (type != "text" && type != "thinking")
            return;
        std::string content = std::move(data["content"].get_ref<std::string&>());
        if (type == "text")
            payload.emplace<Text>(Text{std::move(content)});
        else
            payload.emplace<Thinking>(Thinking{std::move(content)});
    }
    const std::string& text() const {
        return kind() == Kind::Text ? std::get<Text>(payload).content : std::get<Thinking>(payload).content;
    }
    const json& data() const {
        return std::get<json>(payload);
    }
    json snapshot() const {
        if (kind() == Kind::Json)
            return data();
        return {{"type", kind() == Kind::Text ? "text" : "thinking"}, {"content", text()}};
    }
};

// Thread-safe structured session event log, independent of transport.
// push() / finish() are called by producers (turn threads, hook worker).
// pop(cursor) waits for data or completion and reports an idle timeout.
// Active turns remain fully replayable. Completed history keeps a bounded
// tail; subscribed readers pin unread events so trimming never drops their
// output. A late cursor behind the retained tail receives replay_reset.
struct EventChannel : std::enable_shared_from_this<EventChannel> {
    static constexpr size_t completed_byte_limit = 256 * 1024;
    static constexpr size_t completed_event_limit = 256;
    struct Read {
        enum class State { Event, Timeout, Closed };
        State state = State::Closed;
        std::shared_ptr<const SessionEvent> event;
    };
    struct Reader {
        size_t cursor = 0;
        size_t id = 0;
    };

private:
    std::deque<std::shared_ptr<const SessionEvent>> log;
    std::mutex mtx;
    std::condition_variable cv;
    bool done = false;
    size_t first = 0, next = 0, completed_end = 0, bytes = 0, reader_seq = 0;
    std::unordered_map<size_t, size_t> readers;

    // Measure canonical JSON without allocating another response-sized string.
    // Only numeric/binary scalars use dump(); text and nested tool results are
    // counted directly. This keeps byte-budget accounting off the wire path.
    static size_t string_bytes(const std::string& text) {
        size_t size = 2;
        for (unsigned char c : text) {
            if (c == '"' || c == '\\' || c == '\b' || c == '\f' || c == '\n' || c == '\r' || c == '\t')
                size += 2;
            else
                size += c < 0x20 ? 6 : 1;
        }
        return size;
    }
    static size_t payload_bytes(const json& event) {
        if (event.is_string())
            return string_bytes(event.get_ref<const std::string&>());
        if (event.is_object()) {
            size_t size = 2 + (event.empty() ? 0 : event.size() - 1);
            for (const auto& item : event.items())
                size += string_bytes(item.key()) + 1 + payload_bytes(item.value());
            return size;
        }
        if (event.is_array()) {
            size_t size = 2 + (event.empty() ? 0 : event.size() - 1);
            for (const auto& value : event)
                size += payload_bytes(value);
            return size;
        }
        if (event.is_null())
            return 4;
        if (event.is_boolean())
            return event.get<bool>() ? 4 : 5;
        return event.dump().size();
    }

    static size_t event_bytes(const SessionEvent& event) {
        if (event.kind() == SessionEvent::Kind::Json)
            return payload_bytes(event.data()) + 8;
        // Canonical type/content fields plus the existing envelope budget.
        return string_bytes(event.text()) + (event.kind() == SessionEvent::Kind::Text ? 34 : 38);
    }

    void trim() {
        size_t unread = next;
        for (const auto& reader : readers)
            unread = std::min(unread, reader.second);
        while (!log.empty() && first < completed_end && first < unread &&
               (bytes > completed_byte_limit || log.size() > completed_event_limit)) {
            bytes -= event_bytes(*log.front());
            log.pop_front();
            ++first;
        }
    }

    Read pop_locked(size_t& cursor, std::unique_lock<std::mutex>& lock, std::chrono::milliseconds timeout) {
        if (!cv.wait_for(lock, timeout, [this, &cursor] {
                return cursor < next || done;
            }))
            return {Read::State::Timeout, {}};
        if (cursor < first) {
            cursor = first;
            return {Read::State::Event,
                    std::make_shared<const SessionEvent>(
                        json{{"type", "replay_reset"}, {"reason", "completed_history_trimmed"}, {"history_required", true}})};
        }
        if (cursor < next)
            return {Read::State::Event, log[cursor++ - first]};
        return {Read::State::Closed, {}};
    }

public:
    std::shared_ptr<Reader> subscribe(bool active_turn_only = false) {
        std::lock_guard<std::mutex> lock(mtx);
        auto id = ++reader_seq;
        const size_t cursor = active_turn_only ? completed_end : 0;
        readers[id] = cursor;
        return std::shared_ptr<Reader>(new Reader{cursor, id}, [weak = weak_from_this(), id](Reader* reader) {
            delete reader;
            if (auto pipe = weak.lock()) {
                std::lock_guard<std::mutex> guard(pipe->mtx);
                pipe->readers.erase(id);
                pipe->trim();
            }
        });
    }

    std::shared_ptr<const SessionEvent> push(json event, SessionEvent::Detail detail = SessionEvent::Detail::Standard) {
        // Account for the canonical payload plus frame overhead using the old
        // replay budget. Readers share the immutable event instead of copying it.
        const size_t size = payload_bytes(event) + 8;
        auto payload = std::make_shared<const SessionEvent>(std::move(event), detail);
        std::lock_guard<std::mutex> lock(mtx);
        bytes += size;
        log.push_back(payload);
        ++next;
        trim();
        cv.notify_all();
        return payload;
    }
    void complete_turn() {
        std::lock_guard<std::mutex> lock(mtx);
        completed_end = next;
        trim();
    }
    void finish() {
        std::lock_guard<std::mutex> lock(mtx);
        done = true;
        completed_end = next;
        trim();
        cv.notify_all();
    }
    Read pop(size_t& cursor, std::chrono::milliseconds timeout = std::chrono::seconds(15)) {
        std::unique_lock<std::mutex> lock(mtx);
        return pop_locked(cursor, lock, timeout);
    }
    Read pop(Reader& reader, std::chrono::milliseconds timeout = std::chrono::seconds(15)) {
        std::unique_lock<std::mutex> lock(mtx);
        auto event = pop_locked(reader.cursor, lock, timeout);
        readers[reader.id] = reader.cursor;
        trim();
        return event;
    }
    size_t retained_bytes() {
        std::lock_guard<std::mutex> lock(mtx);
        return bytes;
    }
    size_t retained_events() {
        std::lock_guard<std::mutex> lock(mtx);
        return log.size();
    }
};
