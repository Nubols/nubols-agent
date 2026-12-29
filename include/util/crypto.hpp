#pragma once

#include <array>
#include <cstddef>
#include <optional>
#include <string>
#include <vector>

namespace nebula::util {

inline constexpr std::size_t kSha256DigestLength = 32;

bool sha256(const void* data, std::size_t size, unsigned char out[kSha256DigestLength]);
std::optional<std::array<unsigned char, kSha256DigestLength>> sha256_file(const std::string& path);

bool random_bytes(unsigned char* out, std::size_t size);

std::string base64_encode_bytes(const unsigned char* data, std::size_t size);
std::optional<std::string> base64_decode_bytes(const char* data, std::size_t size);

bool verify_rsa_sha256(const std::vector<unsigned char>& modulus, const std::vector<unsigned char>& exponent, const std::string& input,
                       const std::vector<unsigned char>& signature);

// ECDSA on P-256 with SHA-256, as browsers make it: the key is an uncompressed
// point (65 bytes) and the signature is r and s (32 bytes each).
bool verify_p256_sha256(const std::vector<unsigned char>& key, const std::string& input, const std::vector<unsigned char>& signature);

} // namespace nebula::util
