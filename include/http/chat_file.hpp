#pragma once

#include "platform/fs.hpp"
#include "util/json.hpp"

#include <cstdint>
#include <list>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

namespace nebula::http {

// Where each message of a saved chat starts, so a page reads only its own part
// of the file. Positions count messages as load_chat returns them.
struct ChatFileIndex {
    platform::FileStamp stamp;
    std::string revision;
    // One per message, then where the list ends.
    std::vector<std::uint64_t> offsets;
    // Messages that start a turn: user messages, steered ones aside.
    std::vector<std::size_t> turns;
    // The first message the API view shows; the message count when none is.
    std::size_t first_visible = 0;
};

// Reads the file once, holding one message at a time. `outline`, when given,
// receives what outline_of_api_messages returns for the whole chat. Empty when
// the file is not a plain list of messages or changed meanwhile; the caller
// then loads the whole chat, which also recovers damaged files.
std::optional<ChatFileIndex> index_chat_file(const std::string& path, nebula::Json* outline = nullptr);

// The same page as page_of_api_messages gives for the whole chat.
std::optional<nebula::Json> read_chat_page(const std::string& path, const ChatFileIndex& index, std::size_t limit, long long before,
                                           long long after = -1);

// The indexes of the chats opened last, each valid until its file changes.
class ChatIndexCache {
public:
    std::shared_ptr<const ChatFileIndex> get(const std::string& path);
    void put(const std::string& path, std::shared_ptr<const ChatFileIndex> index);

private:
    static constexpr std::size_t kMaxChats = 8;
    std::mutex mutex_;
    std::list<std::pair<std::string, std::shared_ptr<const ChatFileIndex>>> entries_;
};

} // namespace nebula::http
