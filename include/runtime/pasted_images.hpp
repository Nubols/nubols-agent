#pragma once

#include <cstddef>
#include <string>

namespace nebula::runtime {

inline constexpr std::size_t kMaximumInputImage = 10 * 1024 * 1024;
// A pasted PNG, kept privately beneath the state folder until its message is
// sent. Returns its absolute path, or "" when it is not a PNG of usable size.
std::string store_pasted_image(const std::string& png);
// Deletes an image store_pasted_image made; false for any other path.
bool remove_pasted_image(const std::string& path);

} // namespace nebula::runtime
