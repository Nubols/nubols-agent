#include "httplib.h"
#include "linenoise.h"
#include "remote/anthropic_source.hpp"
#include "remote/openai_source.hpp"
#include "remote/responses_source.hpp"
#include "runtime/input_images.hpp"
#include "runtime/pasted_images.hpp"
#include "runtime/paths.hpp"
#include "tui/input_images.hpp"
#include "tui/runtime.hpp"
#include <cassert>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <openssl/evp.h>
#include <sys/stat.h>
#include <thread>
#include <unistd.h>

static void discard_output(const char*, size_t) {}
int main() {
    char directory[] = "/tmp/nubols-image-input-XXXXXX";
    assert(mkdtemp(directory));
    const std::filesystem::path root(directory);
    nebula::runtime::configure_paths({root.string(), (root / "nubols").string()});
    const std::string encoded = "iVBORw0KGgoAAAANSUhEUgAAAAEAAAABCAQAAAC1HAwCAAAAC0lEQVR42mP8/x8AAwMCAO+a3x8AAAAASUVORK5CYII=";
    std::string png(encoded.size(), '\0');
    const int length = EVP_DecodeBlock(reinterpret_cast<unsigned char*>(png.data()),
                                       reinterpret_cast<const unsigned char*>(encoded.data()), encoded.size());
    assert(length > 0);
    png.resize(length - 1);
    std::ofstream(root / "fixture.png", std::ios::binary).write(png.data(), png.size());
    std::ofstream(root / "xclip") << "#!/bin/sh\ncat '" << (root / "fixture.png").string() << "'\n";
    chmod((root / "xclip").c_str(), 0700);
    const std::string path = root.string() + ":" + (getenv("PATH") ? getenv("PATH") : "");
    setenv("PATH", path.c_str(), 1);
    setenv("DISPLAY", ":test", 1);
    unsetenv("WAYLAND_DISPLAY");
    unsetenv("WSL_INTEROP");
    unsetenv("WSL_DISTRO_NAME");
    linenoiseSetOutputCallback(discard_output);
    setenv("LINENOISE_ASSUME_TTY", "1", 1);
    // The runtime keeps pasted images; this stands in for its route.
    httplib::Server server;
    server.Post("/files/pasted-image", [](const httplib::Request& request, httplib::Response& response) {
        const auto path = nebula::runtime::store_pasted_image(request.body);
        response.status = path.empty() ? 400 : 201;
        response.set_content(json{{"path", path}}.dump(), "application/json");
    });
    const int port = server.bind_to_any_port("127.0.0.1");
    std::thread listener([&] {
        server.listen_after_bind();
    });
    server.wait_until_ready();
    tui::connect_runtime({"", "127.0.0.1", port, ""});
    tui::setup_image_input();
    char buffer[512] = {};
    linenoiseState editor{};
    editor.buf = buffer;
    editor.buflen = sizeof(buffer) - 1;
    editor.prompt = "";
    editor.cols = 80;
    editor.ifd = STDIN_FILENO;
    editor.ofd = STDOUT_FILENO;
    assert(linenoiseEditFeedChar(&editor, 22) == linenoiseEditMore);
    assert(std::string(buffer) == "[Image #1]" && editor.pos == 10);
    linenoiseEditFeedChar(&editor, 2);
    assert(editor.pos == 0);
    linenoiseEditFeedChar(&editor, 6);
    assert(editor.pos == 10);
    linenoiseEditFeedChar(&editor, 127);
    assert(editor.len == 0 && editor.pos == 0);
    linenoiseEditFeedChar(&editor, 22);
    assert(std::string(buffer) == "[Image #2]");
    const auto content = tui::attach_draft_images(buffer);
    assert(content.find("[Image #2]\n\nAttached files:\n") == 0);
    assert(std::distance(std::filesystem::directory_iterator(root / "nubols/clipboard"), std::filesystem::directory_iterator{}) == 1);
    const auto images = nebula::runtime::input_images(content);
    assert(images.size() == 1 && images[0].media_type == "image/png" && images[0].label == "[Image #2]");
    json request = {{"system", ""}, {"messages", json::array({{{"role", "user"}, {"content", content}}})}};
    const auto responses = build_openai_responses_request(request, {{"model", "test"}});
    assert(responses["input"][0]["content"].back()["type"] == "input_image");
    assert(responses["input"][0]["content"][1]["text"] == "[Image #2]");
    const auto chat = build_openai_chat_completions_request(request, {{"model", "test"}});
    assert(chat["messages"][0]["content"].back()["type"] == "image_url");
    const auto anthropic = build_anthropic_messages_request(request, {{"model", "test"}});
    assert(anthropic["messages"][0]["content"].back()["source"]["media_type"] == "image/png");
    linenoiseEditFeedChar(&editor, 127);
    linenoiseEditFeedChar(&editor, 22);
    assert(std::string(buffer) == "[Image #1]");
    linenoiseEditFeedChar(&editor, 2);
    linenoiseEditFeedChar(&editor, 4);
    assert(editor.len == 0);
    tui::attach_draft_images("");
    // Platform bridges are subprocess adapters, tested without reading the user's clipboard.
    std::ofstream(root / "wl-paste") << "#!/bin/sh\ncat '" << (root / "fixture.png").string() << "'\n";
    chmod((root / "wl-paste").c_str(), 0700);
    setenv("WAYLAND_DISPLAY", "wayland-test", 1);
    linenoiseEditFeedChar(&editor, 22);
    assert(std::string(buffer) == "[Image #1]");
    linenoiseEditFeedChar(&editor, 23); // Ctrl+W must not split at the marker's internal space.
    assert(editor.len == 0);
    tui::attach_draft_images("");
    std::ofstream(root / "powershell.exe") << "#!/bin/sh\nprintf '%s' '" << encoded << "'\n";
    chmod((root / "powershell.exe").c_str(), 0700);
    setenv("WSL_DISTRO_NAME", "test", 1);
    linenoiseEditFeedChar(&editor, 22);
    assert(std::string(buffer) == "[Image #1]");
    const auto windows_content = tui::attach_draft_images(buffer);
    assert(nebula::runtime::input_images(windows_content).size() == 1);
    linenoiseEditFeedChar(&editor, 127);
    for (const std::string sequence : {"[86;6u", "[118;6u", "[27;6;86~", "[27;6;118~", "[118;6:1u", "[118;6:2u"}) {
        assert(linenoiseBufferInput(sequence.data(), sequence.size()) == 1);
        assert(linenoiseEditFeedChar(&editor, 27) == linenoiseEditMore);
        assert(std::string(buffer) == "[Image #1]");
        linenoiseEditFeedChar(&editor, 127);
        tui::attach_draft_images("");
    }
    const std::string release = "[118;6:3u";
    assert(linenoiseBufferInput(release.data(), release.size()) == 1);
    linenoiseEditFeedChar(&editor, 27);
    assert(editor.len == 0); // Key release must not paste a second image.
    const std::string alt_paste = "v";
    assert(linenoiseBufferInput(alt_paste.data(), alt_paste.size()) == 1);
    linenoiseEditFeedChar(&editor, 27);
    assert(std::string(buffer) == "[Image #1]");
    linenoiseEditFeedChar(&editor, 127);
    tui::attach_draft_images("");
    // Large bracketed text paste collapses to [Copied text #1] with expand hint;
    // pasting the same chunk again expands it inline.
    const std::string big(450, 'A');
    auto feed_paste = [&](const std::string& text) {
        const std::string begin = "[200~";
        assert(linenoiseBufferInput(begin.data(), begin.size()) == 1);
        linenoiseEditFeedChar(&editor, 27);
        for (char ch : text)
            linenoiseEditFeedChar(&editor, ch);
        const std::string end = "[201~";
        assert(linenoiseBufferInput(end.data(), end.size()) == 1);
        linenoiseEditFeedChar(&editor, 27);
    };
    feed_paste(big);
    assert(std::string(buffer) == "[Copied text #1]");
    assert(tui::paste_expand_hint_active(buffer));
    feed_paste(big);
    assert(std::string(buffer) == big);
    assert(!tui::paste_expand_hint_active(buffer));
    editor.len = editor.pos = 0;
    buffer[0] = '\0';
    feed_paste(big);
    assert(std::string(buffer) == "[Copied text #2]");
    assert(tui::attach_draft_images(buffer) == big);
    // Ctrl+U deletes only the current line on multiline input.
    editor.len = editor.pos = 0;
    buffer[0] = '\0';
    feed_paste("line1\nline2");
    assert(std::string(buffer) == "line1\nline2");
    linenoiseEditFeedChar(&editor, 21); // Ctrl+U deletes "line2" only
    assert(std::string(buffer) == "line1\n");
    linenoiseEditFeedChar(&editor, 21); // Ctrl+U at line start removes '\n'
    assert(std::string(buffer) == "line1");
    linenoiseEditFeedChar(&editor, 21); // Ctrl+U deletes "line1"
    assert(editor.len == 0);
    server.stop();
    listener.join();
    std::filesystem::current_path("/tmp");
    std::filesystem::remove_all(root);
}
