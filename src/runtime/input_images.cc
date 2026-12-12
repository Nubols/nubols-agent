#include "runtime/input_images.hpp"
#include "runtime/paths.hpp"
#include <algorithm>
#include <cctype>
#include <filesystem>
#include <fstream>
#include <openssl/evp.h>
#include <regex>
#include <sstream>
#include <stdexcept>
#include <sys/stat.h>
#include <unistd.h>

namespace nebula::runtime {
static const std::string marker = "\n\nAttached files:\n";
std::string visible_input(const std::string& content) {
    const auto start = content.rfind(marker);
    return start == std::string::npos ? content : content.substr(0, start);
}
std::vector<InputImage> input_images(const std::string& content) {
    const auto start = content.rfind(marker);
    if (start == std::string::npos)
        return {};
    std::istringstream paths(content.substr(start + marker.size()));
    std::string path;
    std::vector<InputImage> images;
    size_t total = 0;
    while (std::getline(paths, path)) {
        std::string label;
        const auto separator = path.find('\t');
        if (separator != std::string::npos && path.front() == '[') {
            label = path.substr(0, separator);
            if (!std::regex_match(label, std::regex("\\[Image [1-9][0-9]*\\]")))
                throw std::runtime_error("Invalid image attachment label");
            path.erase(0, separator + 1);
        }
        if (label.empty())
            label = "Image attachment: " + std::filesystem::path(path).filename().string();
        auto extension = std::filesystem::path(path).extension().string();
        std::transform(extension.begin(), extension.end(), extension.begin(), [](unsigned char c) {
            return std::tolower(c);
        });
        const std::string mime = extension == ".png"                             ? "image/png"
                                 : (extension == ".jpg" || extension == ".jpeg") ? "image/jpeg"
                                 : extension == ".webp"                          ? "image/webp"
                                 : extension == ".gif"                           ? "image/gif"
                                                                                 : "";
        if (mime.empty())
            continue;
        if (images.size() >= 10 || !std::filesystem::path(path).is_absolute())
            throw std::runtime_error("Invalid image attachment path or count");
        std::ifstream file(path, std::ios::binary);
        if (!file)
            throw std::runtime_error("Cannot open attached image: " + path);
        std::string bytes(10 * 1024 * 1024 + 1, '\0');
        file.read(bytes.data(), bytes.size());
        bytes.resize(file.gcount());
        total += bytes.size();
        if (bytes.empty() || bytes.size() > 10 * 1024 * 1024 || total > 25 * 1024 * 1024)
            throw std::runtime_error("Image attachments exceed the size limit");
        const bool valid =
            mime == "image/png"    ? bytes.compare(0, 8, "\x89PNG\r\n\x1a\n", 8) == 0
            : mime == "image/jpeg" ? bytes.size() >= 3 && static_cast<unsigned char>(bytes[0]) == 0xff &&
                                         static_cast<unsigned char>(bytes[1]) == 0xd8 && static_cast<unsigned char>(bytes[2]) == 0xff
            : mime == "image/webp" ? bytes.size() >= 12 && bytes.compare(0, 4, "RIFF") == 0 && bytes.compare(8, 4, "WEBP") == 0
                                   : bytes.compare(0, 6, "GIF87a") == 0 || bytes.compare(0, 6, "GIF89a") == 0;
        if (!valid)
            throw std::runtime_error("Unsupported or invalid attached image: " + path);
        std::string encoded(4 * ((bytes.size() + 2) / 3), '\0');
        EVP_EncodeBlock(reinterpret_cast<unsigned char*>(encoded.data()), reinterpret_cast<const unsigned char*>(bytes.data()),
                        bytes.size());
        images.push_back({mime, std::move(encoded), std::move(label)});
    }
    return images;
}

std::string store_pasted_image(const std::string& png) {
    if (png.size() < 8 || png.size() > kMaximumInputImage || png.compare(0, 8, "\x89PNG\r\n\x1a\n", 8) != 0)
        return {};
    const auto directory = nebula_root() / "clipboard";
    std::error_code error;
    std::filesystem::create_directories(directory, error);
    if (error)
        return {};
    chmod(directory.c_str(), 0700);
    std::string path = (directory / "image-XXXXXX.png").string();
    const int fd = mkstemps(path.data(), 4);
    if (fd < 0)
        return {};
    size_t written = 0;
    while (written < png.size()) {
        const auto count = write(fd, png.data() + written, png.size() - written);
        if (count <= 0)
            break;
        written += count;
    }
    close(fd);
    if (written != png.size()) {
        unlink(path.c_str());
        return {};
    }
    return path;
}

bool remove_pasted_image(const std::string& path) {
    const std::filesystem::path image(path);
    const auto name = image.filename().string();
    if (image.parent_path() != nebula_root() / "clipboard" || name.rfind("image-", 0) != 0 || image.extension() != ".png")
        return false;
    struct stat info {};
    return lstat(path.c_str(), &info) == 0 && S_ISREG(info.st_mode) && unlink(path.c_str()) == 0;
}
} // namespace nebula::runtime
