#pragma once

#include <string>

// A message that carries files ends with a list of their paths.
namespace nebula::util {

inline constexpr const char* kAttachedFiles = "\n\nAttached files:\n";

// The message as the user wrote it, without that list.
inline std::string without_attached_files(const std::string& content) {
    const auto start = content.rfind(kAttachedFiles);
    return start == std::string::npos ? content : content.substr(0, start);
}

} // namespace nebula::util
