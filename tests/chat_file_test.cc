#include "http/chat_file.hpp"
#include "http/message_view.hpp"

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <random>
#include <stdexcept>

namespace fs = std::filesystem;
using nebula::http::index_chat_file;
using nebula::http::read_chat_page;

namespace {
void require(bool condition, const std::string& message) {
    if (!condition)
        throw std::runtime_error(message);
}

void write(const std::string& path, const std::string& text) {
    std::ofstream(path, std::ios::binary | std::ios::trunc) << text;
}

// What load_chat returns: the file without the model's thinking.
json whole_chat(const std::string& path) {
    json messages = json::array();
    for (const auto& message : json::parse(std::ifstream(path)))
        if (message.value("role", "") != "thinking")
            messages.push_back(message);
    return messages;
}

// Pages and outline must equal the ones built from the whole chat.
void compare(const std::string& path, const std::vector<size_t>& limits, size_t step) {
    const json raw = whole_chat(path);
    const json view = collapse_messages_for_api(raw);
    json outline;
    const auto index = index_chat_file(path, &outline);
    require(index.has_value(), "reads a list of messages");
    require(index->offsets.size() == raw.size() + 1, "finds every message");
    require(outline.dump() == outline_of_api_messages(view).dump(), "same outline");
    for (const size_t limit : limits)
        for (long long before = -1; before <= static_cast<long long>(raw.size()) + 2;
             before += before < 0 ? 1 : static_cast<long long>(step)) {
            const auto page = read_chat_page(path, *index, limit, before);
            require(page.has_value(), "reads a page");
            const auto expected = page_of_api_messages(view, limit, before);
            if (page->dump() != expected.dump())
                throw std::runtime_error("page of " + std::to_string(limit) + " before " + std::to_string(before) + " of " +
                                         std::to_string(raw.size()) + " messages differs");
            // The same page from an index on: what a client asks for to read forwards.
            const long long after = before < 0 ? static_cast<long long>(raw.size()) / 2 : before / 2;
            const auto part = read_chat_page(path, *index, 1000, before, after);
            const auto rows = page_of_api_messages(view, 1000, before, after);
            require(part.has_value() && part->dump() == rows.dump(), "same page from an index on");
            json wanted = json::array();
            for (const auto& message : view)
                if (const auto at = message.value("history_start_index", 0LL); at >= after && (before < 0 || at < before))
                    wanted.push_back(message);
            require(rows["messages"].dump() == wanted.dump(), "every message from the index on, and none before it");
        }
}

json random_chat(std::mt19937& random) {
    const auto chance = [&](unsigned percent) {
        return random() % 100 < percent;
    };
    const char* const texts[] = {
        "hello", "/help", "/help me\nplease", "", "quote \" back \\ { [ ] } ,", "\u00e9\U0001F600", "/usage 350d", "/context now",
        "]}{[",  "\\\""};
    json chat = json::array();
    const auto count = random() % 40;
    for (unsigned i = 0; i < count; ++i) {
        std::string text = texts[random() % 10];
        if (chance(10))
            for (int k = 0; k < 400; ++k)
                text += "\u00e9 x";
        json message = {{"content", text}, {"created_at_ms", 1000 + i}};
        const auto kind = random() % 12;
        if (kind < 2) {
            message["role"] = "user";
            if (chance(30))
                message["steered"] = chance(70);
            if (chance(20))
                message["display_content"] = "shown " + text;
        } else if (kind < 4) {
            message["role"] = "assistant";
            message["responses_state"] = {{"secret", 1}};
        } else if (kind < 8) {
            chat.push_back({{"role", "tool_use"}, {"name", "read_file"}, {"id", std::to_string(i)}, {"args", {{"path", text}}}});
            if (chance(15))
                continue;
            message = {
                {"role", "tool_result"}, {"id", std::to_string(i)}, {"result", {{"text", text}}}, {"completed_at_ms", 2000 + i}};
        } else if (kind == 8)
            message["role"] = "thinking";
        else if (kind == 9) {
            message["role"] = "event";
            message["silent"] = chance(60);
            if (chance(30))
                message.update({{"hook", "workspace"}, {"passive", true}, {"change_id", "c"}});
        } else
            message["role"] = kind == 10 ? "command" : "shell";
        chat.push_back(message);
    }
    return chat;
}

void refuses(const std::string& path, const std::string& text) {
    write(path, text);
    require(!index_chat_file(path), "leaves to the full reader: " + text);
}
} // namespace

int main(int argc, char** argv) {
    const auto directory = fs::temp_directory_path() / ("nubols-chat-file-" + std::to_string(std::random_device{}()));
    fs::create_directories(directory);
    const std::string path = (directory / "chat.json").string();
    int status = 0;
    try {
        // Other chats, given by path, are only read.
        for (int i = 1; i < argc; ++i)
            compare(argv[i], {1, 20, 1000}, 97);
        std::mt19937 random(11);
        for (int i = 0; i < 1500; ++i) {
            const json chat = random_chat(random);
            write(path, i % 3 ? chat.dump(2) + "\n" : chat.dump());
            compare(path, {1, 3, 20}, 1);
        }
        // Messages larger than one read of the file, and cut by it anywhere.
        json large = json::array();
        for (int i = 0; i < 40; ++i)
            large.push_back(
                {{"role", i % 2 ? "assistant" : "user"}, {"content", std::string(static_cast<size_t>(i) * 3001, i % 3 ? '"' : '\\')}});
        write(path, large.dump(2));
        compare(path, {1, 5}, 7);

        const auto index = index_chat_file(path);
        nebula::http::ChatIndexCache cache;
        cache.put(path, std::make_shared<const nebula::http::ChatFileIndex>(*index));
        require(cache.get(path) != nullptr, "keeps an index while the file is the same");
        write(path + ".new", "[]");
        fs::rename(path + ".new", path);
        require(!read_chat_page(path, *index, 5, -1) && !cache.get(path), "an index ends with its file");
        compare(path, {1}, 1);

        for (const char* text : {"", "{}", "[", "[1]", "[{}", "[{},]", "[{} {}]", "[,{}]", "[{\"a\":}]", "[{\"a\":1]}", "[{}]x",
                                 "[{\"role\":1}]", "\xEF\xBB\xBF[]", "[{\"role\":\"user\",\"content\":\"\xFF\"}]"})
            refuses(path, text);
        require(!index_chat_file(path + ".missing"), "no file, no index");
        std::cout << "PASS: chat pages read from their part of the file\n";
    } catch (const std::exception& failure) {
        std::cerr << "FAIL: " << failure.what() << "\n";
        status = 1;
    }
    fs::remove_all(directory);
    return status;
}
