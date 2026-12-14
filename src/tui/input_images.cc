#include "tui/input_images.hpp"
#include "linenoise.h"
#include "tui/runtime.hpp"
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <filesystem>
#include <map>
#include <openssl/evp.h>
#include <poll.h>
#include <signal.h>
#include <sys/wait.h>
#include <unistd.h>
#include <vector>

namespace tui {
namespace {
std::map<unsigned, std::string> images;
unsigned next_image = 1;
std::map<unsigned, std::string> pasted_texts;
unsigned next_pasted_text = 1;
std::string last_collapsed_token;
std::string last_collapsed_text;
std::chrono::steady_clock::time_point expand_hint_until{};

constexpr size_t kLargePasteBytes = 400;
constexpr size_t kLargePasteNewlines = 5;

std::string image_token(unsigned number) {
    return "[Image #" + std::to_string(number) + "]";
}
std::string copied_text_token(unsigned number) {
    return "[Copied text #" + std::to_string(number) + "]";
}
struct DraftCleanup {
    ~DraftCleanup() {
        for (const auto& entry : images)
            unlink(entry.second.c_str());
    }
} draft_cleanup;

// The clipboard belongs to the terminal host, not the agent loop or HTTP server.
std::string clipboard_command(const std::vector<std::string>& arguments) {
    int pipefd[2];
    if (pipe(pipefd) != 0)
        return {};
    std::vector<char*> argv;
    for (const auto& arg : arguments)
        argv.push_back(const_cast<char*>(arg.c_str()));
    argv.push_back(nullptr);
    const auto pid = fork();
    if (pid == 0) {
        dup2(pipefd[1], STDOUT_FILENO);
        const int nullfd = open("/dev/null", O_RDWR);
        if (nullfd >= 0) {
            dup2(nullfd, STDERR_FILENO);
            dup2(nullfd, STDIN_FILENO);
            close(nullfd);
        }
        close(pipefd[0]);
        close(pipefd[1]);
        execvp(argv[0], argv.data());
        _exit(127);
    }
    close(pipefd[1]);
    if (pid < 0) {
        close(pipefd[0]);
        return {};
    }
    std::string output;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(6);
    bool complete = false;
    while (std::chrono::steady_clock::now() < deadline && output.size() <= 14 * 1024 * 1024) {
        pollfd descriptor{pipefd[0], POLLIN | POLLHUP, 0};
        if (poll(&descriptor, 1, 100) <= 0)
            continue;
        char bytes[8192];
        const auto count = read(pipefd[0], bytes, sizeof(bytes));
        if (count <= 0) {
            complete = true;
            break;
        }
        output.append(bytes, count);
    }
    close(pipefd[0]);
    if (!complete)
        kill(pid, SIGKILL);
    int status = 0;
    waitpid(pid, &status, 0);
    return complete && WIFEXITED(status) && WEXITSTATUS(status) == 0 ? output : std::string{};
}

char* paste_image(const char* draft, size_t available) {
    size_t total = 0;
    for (auto it = images.begin(); it != images.end();) {
        if (std::string(draft).find(image_token(it->first)) == std::string::npos) {
            unlink(it->second.c_str());
            it = images.erase(it);
        } else {
            std::error_code error;
            total += std::filesystem::file_size(it->second, error);
            ++it;
        }
    }
    if (images.size() >= 10)
        return nullptr;
    const std::string token = image_token(next_image);
    if (available < token.size())
        return nullptr;
    std::string png;
    if (getenv("WSL_DISTRO_NAME") || getenv("WSL_INTEROP")) {
        const auto encoded =
            clipboard_command({"powershell.exe", "-NoProfile", "-STA", "-Command",
                               "Add-Type -AssemblyName System.Windows.Forms; Add-Type -AssemblyName System.Drawing; "
                               "$i=[Windows.Forms.Clipboard]::GetImage(); if($null -ne $i){$s=New-Object IO.MemoryStream; "
                               "$i.Save($s,[Drawing.Imaging.ImageFormat]::Png); "
                               "[Console]::Write([Convert]::ToBase64String($s.ToArray())); $i.Dispose(); $s.Dispose()}"});
        if (!encoded.empty() && encoded.size() % 4 == 0) {
            png.resize(encoded.size() / 4 * 3);
            const auto length = EVP_DecodeBlock(reinterpret_cast<unsigned char*>(png.data()),
                                                reinterpret_cast<const unsigned char*>(encoded.data()), encoded.size());
            if (length < 0)
                png.clear();
            else {
                size_t padding = encoded.back() == '=' ? 1 : 0;
                if (encoded.size() > 1 && encoded[encoded.size() - 2] == '=')
                    ++padding;
                png.resize(length - padding);
            }
        }
    } else if (getenv("WAYLAND_DISPLAY"))
        png = clipboard_command({"wl-paste", "--no-newline", "--type", "image/png"});
    else if (getenv("DISPLAY"))
        png = clipboard_command({"xclip", "-selection", "clipboard", "-t", "image/png", "-o"});
    if (total + png.size() > 25 * 1024 * 1024)
        return nullptr;
    try {
        images[next_image] = runtime().upload("/files/pasted-image", png, "image/png").at("path");
    } catch (const nebula::client::RuntimeError&) {
        return nullptr; // nothing usable on the clipboard
    }
    ++next_image;
    return strdup(token.c_str());
}
char* handle_text_paste(const char* draft, size_t paste_start, size_t paste_end, size_t* replace_start, size_t* replace_end) {
    if (!draft || paste_end <= paste_start)
        return nullptr;
    const std::string pasted(draft + paste_start, paste_end - paste_start);
    size_t newlines = 0;
    for (char ch : pasted)
        if (ch == '\n')
            ++newlines;
    if (pasted.size() < kLargePasteBytes && newlines < kLargePasteNewlines) {
        expand_hint_until = {};
        return nullptr;
    }
    // Pasting the exact same large chunk again immediately after its collapsed
    // chip expands it inline instead of creating a duplicate chip.
    if (!last_collapsed_token.empty() && pasted == last_collapsed_text && paste_start >= last_collapsed_token.size() &&
        memcmp(draft + paste_start - last_collapsed_token.size(), last_collapsed_token.data(), last_collapsed_token.size()) == 0) {
        *replace_start = paste_start - last_collapsed_token.size();
        *replace_end = paste_end;
        for (auto it = pasted_texts.begin(); it != pasted_texts.end(); ++it) {
            if (copied_text_token(it->first) == last_collapsed_token) {
                pasted_texts.erase(it);
                break;
            }
        }
        last_collapsed_token.clear();
        last_collapsed_text.clear();
        expand_hint_until = {};
        return strdup(pasted.c_str());
    }
    const std::string prefix(draft, paste_start);
    const std::string suffix(draft + paste_end);
    for (auto it = pasted_texts.begin(); it != pasted_texts.end();) {
        const std::string tok = copied_text_token(it->first);
        if (prefix.find(tok) == std::string::npos && suffix.find(tok) == std::string::npos)
            it = pasted_texts.erase(it);
        else
            ++it;
    }
    const unsigned id = next_pasted_text++;
    pasted_texts[id] = pasted;
    const std::string token = copied_text_token(id);
    last_collapsed_token = token;
    last_collapsed_text = pasted;
    expand_hint_until = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    *replace_start = paste_start;
    *replace_end = paste_end;
    return strdup(token.c_str());
}
char* submit_images(const char* text) {
    return strdup(attach_draft_images(text).c_str());
}

bool match_token_prefix(const char* text, size_t length, size_t pos, const char* prefix, size_t prefix_len, size_t* closing) {
    if (pos + prefix_len + 1 >= length || memcmp(text + pos, prefix, prefix_len) != 0)
        return false;
    if (text[pos + prefix_len] < '1' || text[pos + prefix_len] > '9')
        return false;
    size_t c = pos + prefix_len + 1;
    while (c < length && text[c] >= '0' && text[c] <= '9')
        ++c;
    if (c < length && text[c] == ']') {
        *closing = c;
        return true;
    }
    return false;
}
} // namespace

int image_span(const char* text, size_t length, size_t position, size_t* start, size_t* end) {
    for (size_t i = 0; i < length; ++i) {
        if (text[i] != '[')
            continue;
        size_t closing = 0;
        if ((match_token_prefix(text, length, i, "[Image #", 8, &closing) ||
             match_token_prefix(text, length, i, "[Copied text #", 14, &closing)) &&
            position >= i && position <= closing) {
            *start = i;
            *end = closing + 1;
            return 1;
        }
    }
    return 0;
}

bool paste_expand_hint_active(const std::string& draft) {
    if (last_collapsed_token.empty() || std::chrono::steady_clock::now() >= expand_hint_until)
        return false;
    // Show the hint only while the draft still ends with the collapsed chip.
    if (draft.size() < last_collapsed_token.size() ||
        draft.compare(draft.size() - last_collapsed_token.size(), last_collapsed_token.size(), last_collapsed_token) != 0) {
        expand_hint_until = {};
        return false;
    }
    return true;
}

std::string attach_draft_images(const std::string& text) {
    std::string expanded = text;
    for (const auto& [number, body] : pasted_texts) {
        const std::string tok = copied_text_token(number);
        size_t pos = 0;
        while ((pos = expanded.find(tok, pos)) != std::string::npos) {
            expanded.replace(pos, tok.size(), body);
            pos += body.size();
        }
    }
    pasted_texts.clear();
    next_pasted_text = 1;
    last_collapsed_token.clear();
    last_collapsed_text.clear();
    expand_hint_until = {};

    std::string paths;
    for (const auto& [number, path] : images) {
        const std::string tok = image_token(number);
        if (expanded.find(tok) != std::string::npos)
            paths += tok + "\t" + path + "\n";
        else
            unlink(path.c_str());
    }
    images.clear();
    next_image = 1;
    if (paths.empty())
        return expanded;
    paths.pop_back();
    return expanded + "\n\nAttached files:\n" + paths;
}
void setup_image_input() {
    linenoiseSetPasteCallback(paste_image);
    linenoiseSetTextPasteCallback(handle_text_paste);
    linenoiseSetSpanCallback(image_span);
    linenoiseSetSubmitCallback(submit_images);
}
} // namespace tui
