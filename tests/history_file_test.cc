// Saving a chat writes only what changed, gives the same file as writing all of
// it, and never loses an earlier message when it is cut short.
#include "session/history_file.hpp"
#include "util/json_io.hpp"

#include <algorithm>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>

using nebula::Json;
namespace history = nebula::history;
namespace fs = std::filesystem;

namespace {
void require(bool ok, const std::string& what) {
    if (!ok) {
        std::cerr << "FAIL: " << what << "\n";
        std::exit(1);
    }
}
std::string slurp(const std::string& path) {
    std::ifstream input(path, std::ios::binary);
    return {std::istreambuf_iterator<char>(input), {}};
}
void put(const std::string& path, const std::string& text) {
    std::ofstream(path, std::ios::binary | std::ios::trunc) << text;
}
std::uint64_t inode(const std::string& path) {
    nebula::platform::FileStamp stamp;
    require(nebula::platform::stat_file_stamp(path, stamp), "stamp");
    return stamp.ino;
}
Json message(const std::string& role, const std::string& content) {
    return {{"role", role},
            {"content", content},
            {"nested", {{"list", Json::array({1, 2})}, {"none", Json::array()}, {"object", Json::object()}}}};
}
Json chat() {
    return Json::array({message("user", "first \"quoted\" ] } , [ {"),
                        message("assistant", "línea\nnueva \\ \u2028"),
                        {{"role", "tool_use"}, {"id", "a"}, {"args", {{"role", "user"}}}},
                        message("user", "second")});
}
} // namespace

int main() {
    const fs::path dir =
        fs::temp_directory_path() / ("history-file-test-" + std::to_string(std::rand()) + std::to_string(::time(nullptr)));
    fs::create_directories(dir);
    const std::string path = (dir / "chat.json").string(), whole = (dir / "whole.json").string();
    const auto same_as_whole = [&](const Json& messages, const std::string& what) {
        require(nebula::json_io::atomic_write_json(whole, messages), "reference");
        require(slurp(path) == slurp(whole), "same file as writing everything: " + what);
        require(history::read(path) == messages, "reads back: " + what);
    };

    // New, unchanged, added to, draft replaced, edited, shortened, emptied.
    Json messages = chat();
    history::Cursor cursor;
    history::write(path, messages, cursor);
    same_as_whole(messages, "new");
    auto stamp = cursor.stamp;
    history::write(path, messages, cursor);
    require(cursor.stamp == stamp, "an unchanged chat is not written");
    [[maybe_unused]] const auto file = inode(path);
    messages.push_back(message("assistant", "draft"));
    history::write(path, messages, cursor);
    same_as_whole(messages, "added");
    require(!(cursor.stamp == stamp), "each save has its own revision");
    for (const std::string text : {"draft that grew", "short", "samex", "samey"}) {
        stamp = cursor.stamp;
        messages.back() = message("assistant", text);
        history::write(path, messages, cursor);
        same_as_whole(messages, text);
        require(!(cursor.stamp == stamp), "each draft has its own revision");
    }
#ifndef _WIN32
    require(inode(path) == file, "adding and drafts write in place");
#endif
    // Without a cursor, or with one of another state of the file.
    history::Cursor stale = cursor;
    messages.push_back(message("event", "added by another writer"));
    history::Cursor fresh;
    history::write(path, messages, fresh);
    messages.push_back(message("assistant", "after it"));
    history::write(path, messages, stale);
    same_as_whole(messages, "outdated cursor");
    // The user's own words are only replaced by swapping the file.
    messages[3]["request_id"] = "r";
    [[maybe_unused]] const std::string old = slurp(path);
    {
#ifndef _WIN32 // Windows does not replace a file that is being read.
        std::ifstream reader(path, std::ios::binary);
#endif
        history::write(path, messages, stale);
#ifndef _WIN32
        require(inode(path) != file, "an edit swaps the file");
        require(std::string(std::istreambuf_iterator<char>(reader), {}) == old, "its readers keep the old one");
#endif
    }
    same_as_whole(messages, "edited");
    messages.erase(messages.begin() + 2, messages.end());
    history::write(path, messages, stale);
    same_as_whole(messages, "shortened");
    messages = Json::array();
    history::write(path, messages, stale);
    same_as_whole(messages, "emptied");
    messages = chat();
    history::write(path, messages, stale);
    same_as_whole(messages, "filled again");

    // Messages left on disk are kept, and can never be written.
    Json live = messages;
    live[0] = live[1] = history::omitted_message();
    live.push_back(message("assistant", "answer"));
    messages.push_back(live.back());
    history::Cursor none;
    history::write(path, live, none);
    same_as_whole(messages, "left on disk");
    live[2]["id"] = "b";
    messages[2]["id"] = "b";
    history::write(path, live, none);
    same_as_whole(messages, "edited after messages left on disk");
    const std::string before = slurp(path);
    for (const Json& wrong : {Json::array({history::omitted_message(), history::omitted_message(), history::omitted_message(),
                                           history::omitted_message(), history::omitted_message(), history::omitted_message()})}) {
        bool refused = false;
        try {
            history::Cursor any;
            history::write(path, wrong, any);
        } catch (const std::exception&) {
            refused = true;
        }
        require(refused && slurp(path) == before, "never writes a stand-in");
    }

    // A change before messages left on disk keeps those too.
    live[0] = message("user", "changed");
    messages[0] = live[0];
    history::write(path, live, none);
    same_as_whole(messages, "changed before messages left on disk");
    // The same messages laid out or escaped by another program.
    for (const std::string& text : {messages.dump(), messages.dump(4, ' ', true)}) {
        put(path, text);
        history::Cursor other;
        live = messages;
        live[1] = history::omitted_message();
        live.push_back(message("assistant", "one more"));
        history::write(path, live, other);
        require(slurp(path).rfind(text.substr(0, text.find_last_of('}') + 1), 0) == 0, "what is there stays untouched");
        Json expected = messages;
        expected.push_back(live.back());
        require(history::read(path) == expected, "adds after another layout");
        live[2]["id"] = "c";
        expected[2]["id"] = "c";
        history::write(path, live, other);
        require(history::read(path) == expected, "edits another layout");
    }

    // A long turn leaves its own replies on disk too, and may change one before.
    fs::remove(path);
    history::Cursor turn;
    messages = Json::array({message("user", "go")});
    history::write(path, messages, turn);
    for (const char* text : {"one", "two", "three"})
        messages.push_back(message("assistant", text));
    history::write(path, messages, turn);
    live = messages;
    live[1] = message("assistant", "one, changed");
    live[2] = history::omitted_message();
    messages[1] = live[1];
    history::write(path, live, turn);
    same_as_whole(messages, "changed before a reply left on disk");

    // Thinking is not part of the history; other layouts are understood.
    Json thinking = messages;
    thinking.insert(thinking.begin() + 1, message("thinking", "hidden"));
    put(path, thinking.dump());
    history::Cursor compact;
    messages.push_back(message("user", "next"));
    require(history::scan(path).ends.size() == messages.size() - 1, "thinking has no position");
    history::write(path, messages, compact);
    require(history::read(path) == messages, "adds to a file with another layout");
    require(history::read_last(path, 2) == Json::array({messages[messages.size() - 2], messages.back()}), "reads the last messages");
    require(history::read_last(path, 99) == messages, "reads fewer when there are fewer");

    // A save cut short after any number of bytes.
    messages = chat();
    fs::remove(path);
    fs::remove(path + ".bak");
    history::Cursor start;
    history::write(path, messages, start);
    const auto keep = start.ends.back();
    Json longer = messages;
    longer.push_back(message("assistant", "a reply"));
    longer.push_back(message("tool_use", "a call"));
    history::write(path, longer, start);
    const std::string full = slurp(path);
    std::cerr.setstate(std::ios::failbit);
    for (std::size_t cut = keep; cut < full.size(); ++cut) {
        for (const std::string& rest : {std::string(), std::string(7, '\0')}) {
            put(path, full.substr(0, cut) + rest);
            const Json found = history::read(path);
            require(found.size() >= messages.size() && found.size() <= longer.size() &&
                        std::equal(found.begin(), found.end(), longer.begin()),
                    "cut at " + std::to_string(cut));
            Json next = found;
            next.push_back(message("user", "go on"));
            history::Cursor after;
            history::write(path, next, after);
            same_as_whole(next, "continues after a cut at " + std::to_string(cut));
        }
    }
    // Damage in the middle: the copy has more.
    put(path + ".bak", full);
    std::string damaged = full;
    damaged[keep / 2] = '\0';
    put(path, damaged);
    require(history::read(path) == longer, "recovers from the copy");
    std::cerr.clear();
    fs::remove_all(dir);
    std::cout << "history_file_test passed\n";
}
