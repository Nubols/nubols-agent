#pragma once
#include <string>
#include <vector>

namespace nebula::runtime {
struct InputImage {
    std::string media_type, base64, label;
};
// Shared, explicit attachment-footer contract used by the TUI and Runtime UI.
std::vector<InputImage> input_images(const std::string& content);
std::string visible_input(const std::string& content);
} // namespace nebula::runtime
