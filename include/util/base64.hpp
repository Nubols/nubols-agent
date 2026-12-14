#pragma once

#include "util/crypto.hpp"

#include <optional>
#include <string>

namespace nebula::util {

inline std::string base64_encode(const std::string& bytes) {
    return base64_encode_bytes(reinterpret_cast<const unsigned char*>(bytes.data()), bytes.size());
}

inline std::optional<std::string> base64_decode(const std::string& text) {
    return base64_decode_bytes(text.data(), text.size());
}

} // namespace nebula::util
