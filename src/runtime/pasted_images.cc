#include "runtime/pasted_images.hpp"
#include "platform/fs.hpp"
#include "platform/process.hpp"
#include "runtime/paths.hpp"

#include <atomic>
#include <filesystem>

namespace nebula::runtime {
namespace {
std::atomic<unsigned long> g_image_seq{0};
} // namespace

std::string store_pasted_image(const std::string& png) {
    if (png.size() < 8 || png.size() > kMaximumInputImage || png.compare(0, 8, "\x89PNG\r\n\x1a\n", 8) != 0)
        return {};
    const auto directory = nebula_root() / "clipboard";
    std::error_code error;
    std::filesystem::create_directories(directory, error);
    if (error)
        return {};
    nebula::platform::restrict_dir_permissions(directory);
    for (int attempt = 0; attempt < 32; ++attempt) {
        const auto path = directory / ("image-" + std::to_string(nebula::platform::process_id()) + "-" +
                                       std::to_string(++g_image_seq) + ".png");
        if (nebula::platform::create_new_file(path, png.data(), png.size(), 0600))
            return path.string();
    }
    return {};
}

bool remove_pasted_image(const std::string& path) {
    const std::filesystem::path image(path);
    const auto name = image.filename().string();
    if (image.parent_path() != nebula_root() / "clipboard" || name.rfind("image-", 0) != 0 || image.extension() != ".png")
        return false;
    std::error_code ec;
    const auto status = std::filesystem::symlink_status(image, ec);
    return !ec && status.type() == std::filesystem::file_type::regular && std::filesystem::remove(image, ec) && !ec;
}

} // namespace nebula::runtime
