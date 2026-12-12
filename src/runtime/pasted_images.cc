#include "runtime/pasted_images.hpp"
#include "runtime/paths.hpp"

#include <cstdlib>
#include <filesystem>
#include <sys/stat.h>
#include <unistd.h>

namespace nebula::runtime {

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
