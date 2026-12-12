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
        if (std::string(draft).find("[Image " + std::to_string(it->first) + "]") == std::string::npos) {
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
    const std::string token = "[Image " + std::to_string(next_image) + "]";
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
char* submit_images(const char* text) {
    return strdup(attach_draft_images(text).c_str());
}
} // namespace

int image_span(const char* text, size_t length, size_t position, size_t* start, size_t* end) {
    for (size_t i = 0; i + 8 < length; ++i) {
        if (memcmp(text + i, "[Image ", 7) != 0 || text[i + 7] < '1' || text[i + 7] > '9')
            continue;
        size_t closing = i + 8;
        while (closing < length && text[closing] >= '0' && text[closing] <= '9')
            ++closing;
        if (closing < length && text[closing] == ']' && position >= i && position <= closing) {
            *start = i;
            *end = closing + 1;
            return 1;
        }
    }
    return 0;
}
std::string attach_draft_images(const std::string& text) {
    std::string paths;
    for (const auto& [number, path] : images) {
        if (text.find("[Image " + std::to_string(number) + "]") != std::string::npos)
            paths += "[Image " + std::to_string(number) + "]\t" + path + "\n";
        else
            unlink(path.c_str());
    }
    images.clear();
    next_image = 1;
    if (paths.empty())
        return text;
    paths.pop_back();
    return text + "\n\nAttached files:\n" + paths;
}
void setup_image_input() {
    linenoiseSetPasteCallback(paste_image);
    linenoiseSetSpanCallback(image_span);
    linenoiseSetSubmitCallback(submit_images);
}
} // namespace tui
