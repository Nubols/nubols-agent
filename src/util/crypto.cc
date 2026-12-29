#include "util/crypto.hpp"

#include <array>
#include <cerrno>
#include <fstream>
#include <memory>

#ifdef NUBOLS_USE_MBEDTLS
#    include <mbedtls/base64.h>
#    include <mbedtls/ctr_drbg.h>
#    include <mbedtls/ecdsa.h>
#    include <mbedtls/ecp.h>
#    include <mbedtls/entropy.h>
#    include <mbedtls/md.h>
#    include <mbedtls/rsa.h>
#    include <mbedtls/sha256.h>
#else
#    include <openssl/bn.h>
#    include <openssl/core_names.h>
#    include <openssl/ecdsa.h>
#    include <openssl/evp.h>
#    include <openssl/param_build.h>
#    include <openssl/rand.h>
#    include <openssl/sha.h>
#endif

namespace nebula::util {

#ifdef NUBOLS_USE_MBEDTLS

bool sha256(const void* data, std::size_t size, unsigned char out[kSha256DigestLength]) {
    return mbedtls_sha256(reinterpret_cast<const unsigned char*>(data), size, out, 0) == 0;
}

std::optional<std::array<unsigned char, kSha256DigestLength>> sha256_file(const std::string& path) {
    std::ifstream input(path, std::ios::binary);
    if (!input)
        return std::nullopt;
    mbedtls_sha256_context ctx;
    mbedtls_sha256_init(&ctx);
    int rc = mbedtls_sha256_starts(&ctx, 0);
    std::array<char, 8192> buffer{};
    while (rc == 0 && (input.read(buffer.data(), buffer.size()) || input.gcount()))
        rc = mbedtls_sha256_update(&ctx, reinterpret_cast<const unsigned char*>(buffer.data()),
                                   static_cast<std::size_t>(input.gcount()));
    std::array<unsigned char, kSha256DigestLength> digest{};
    if (rc == 0 && !input.bad())
        rc = mbedtls_sha256_finish(&ctx, digest.data());
    else
        rc = -1;
    mbedtls_sha256_free(&ctx);
    if (rc != 0)
        return std::nullopt;
    return digest;
}

bool random_bytes(unsigned char* out, std::size_t size) {
    if (size == 0)
        return true;
    mbedtls_entropy_context entropy;
    mbedtls_ctr_drbg_context ctr_drbg;
    mbedtls_entropy_init(&entropy);
    mbedtls_ctr_drbg_init(&ctr_drbg);
    static constexpr unsigned char kPers[] = "nubols";
    int rc = mbedtls_ctr_drbg_seed(&ctr_drbg, mbedtls_entropy_func, &entropy, kPers, sizeof(kPers) - 1);
    if (rc == 0)
        rc = mbedtls_ctr_drbg_random(&ctr_drbg, out, size);
    mbedtls_ctr_drbg_free(&ctr_drbg);
    mbedtls_entropy_free(&entropy);
    return rc == 0;
}

std::string base64_encode_bytes(const unsigned char* data, std::size_t size) {
    if (size == 0)
        return {};
    std::string out(4 * ((size + 2) / 3) + 1, '\0');
    std::size_t written = 0;
    if (mbedtls_base64_encode(reinterpret_cast<unsigned char*>(out.data()), out.size(), &written, data, size) != 0)
        return {};
    out.resize(written);
    return out;
}

std::optional<std::string> base64_decode_bytes(const char* data, std::size_t size) {
    if (size == 0)
        return std::string{};
    if (size % 4 != 0)
        return std::nullopt;
    std::string out(size / 4 * 3 + 1, '\0');
    std::size_t written = 0;
    if (mbedtls_base64_decode(reinterpret_cast<unsigned char*>(out.data()), out.size(), &written,
                              reinterpret_cast<const unsigned char*>(data), size) != 0)
        return std::nullopt;
    out.resize(written);
    return out;
}

bool verify_rsa_sha256(const std::vector<unsigned char>& modulus, const std::vector<unsigned char>& exponent, const std::string& input,
                       const std::vector<unsigned char>& signature) {
    if (modulus.size() < 256 || modulus.size() > 1024 || exponent.empty() || exponent.size() > 8 || signature.size() != modulus.size())
        return false;
    unsigned char hash[kSha256DigestLength];
    if (!sha256(input.data(), input.size(), hash))
        return false;
    mbedtls_rsa_context rsa;
    mbedtls_rsa_init(&rsa);
    int rc = mbedtls_rsa_import_raw(&rsa, modulus.data(), modulus.size(), nullptr, 0, nullptr, 0, nullptr, 0, exponent.data(),
                                    exponent.size());
    if (rc == 0)
        rc = mbedtls_rsa_complete(&rsa);
    if (rc == 0)
        rc = mbedtls_rsa_pkcs1_verify(&rsa, MBEDTLS_MD_SHA256, kSha256DigestLength, hash, signature.data());
    mbedtls_rsa_free(&rsa);
    return rc == 0;
}

bool verify_p256_sha256(const std::vector<unsigned char>& key, const std::string& input, const std::vector<unsigned char>& signature) {
    unsigned char digest[kSha256DigestLength];
    if (key.size() != 65 || key[0] != 4 || signature.size() != 64 || !sha256(input.data(), input.size(), digest))
        return false;
    mbedtls_ecp_group group;
    mbedtls_ecp_point point;
    mbedtls_mpi r, s;
    mbedtls_ecp_group_init(&group);
    mbedtls_ecp_point_init(&point);
    mbedtls_mpi_init(&r);
    mbedtls_mpi_init(&s);
    const bool valid = mbedtls_ecp_group_load(&group, MBEDTLS_ECP_DP_SECP256R1) == 0 &&
                       mbedtls_ecp_point_read_binary(&group, &point, key.data(), key.size()) == 0 &&
                       mbedtls_ecp_check_pubkey(&group, &point) == 0 && mbedtls_mpi_read_binary(&r, signature.data(), 32) == 0 &&
                       mbedtls_mpi_read_binary(&s, signature.data() + 32, 32) == 0 &&
                       mbedtls_ecdsa_verify(&group, digest, sizeof(digest), &point, &r, &s) == 0;
    mbedtls_mpi_free(&s);
    mbedtls_mpi_free(&r);
    mbedtls_ecp_point_free(&point);
    mbedtls_ecp_group_free(&group);
    return valid;
}

#else

bool sha256(const void* data, std::size_t size, unsigned char out[kSha256DigestLength]) {
    return SHA256(reinterpret_cast<const unsigned char*>(data), size, out) != nullptr;
}

std::optional<std::array<unsigned char, kSha256DigestLength>> sha256_file(const std::string& path) {
    std::ifstream input(path, std::ios::binary);
    if (!input)
        return std::nullopt;
    std::unique_ptr<EVP_MD_CTX, decltype(&EVP_MD_CTX_free)> hash(EVP_MD_CTX_new(), EVP_MD_CTX_free);
    if (!hash || EVP_DigestInit_ex(hash.get(), EVP_sha256(), nullptr) != 1)
        return std::nullopt;
    std::array<char, 8192> buffer{};
    while (input.read(buffer.data(), buffer.size()) || input.gcount()) {
        if (EVP_DigestUpdate(hash.get(), buffer.data(), static_cast<std::size_t>(input.gcount())) != 1)
            return std::nullopt;
    }
    if (input.bad())
        return std::nullopt;
    std::array<unsigned char, EVP_MAX_MD_SIZE> digest{};
    unsigned length = 0;
    if (EVP_DigestFinal_ex(hash.get(), digest.data(), &length) != 1 || length != kSha256DigestLength)
        return std::nullopt;
    std::array<unsigned char, kSha256DigestLength> out{};
    for (std::size_t i = 0; i < kSha256DigestLength; ++i)
        out[i] = digest[i];
    return out;
}

bool random_bytes(unsigned char* out, std::size_t size) {
    if (size == 0)
        return true;
    return RAND_bytes(out, static_cast<int>(size)) == 1;
}

std::string base64_encode_bytes(const unsigned char* data, std::size_t size) {
    if (size == 0)
        return {};
    std::string out(4 * ((size + 2) / 3) + 1, '\0');
    const int written = EVP_EncodeBlock(reinterpret_cast<unsigned char*>(out.data()), data, static_cast<int>(size));
    if (written < 0)
        return {};
    out.resize(static_cast<std::size_t>(written));
    return out;
}

std::optional<std::string> base64_decode_bytes(const char* data, std::size_t size) {
    if (size == 0)
        return std::string{};
    if (size % 4 != 0)
        return std::nullopt;
    std::string out(size / 4 * 3 + 1, '\0');
    const int written = EVP_DecodeBlock(reinterpret_cast<unsigned char*>(out.data()), reinterpret_cast<const unsigned char*>(data),
                                        static_cast<int>(size));
    if (written < 0)
        return std::nullopt;
    std::size_t padding = 0;
    while (padding < 2 && padding < size && data[size - 1 - padding] == '=')
        ++padding;
    out.resize(static_cast<std::size_t>(written) - padding);
    return out;
}

bool verify_rsa_sha256(const std::vector<unsigned char>& modulus, const std::vector<unsigned char>& exponent, const std::string& input,
                       const std::vector<unsigned char>& signature) {
    if (modulus.size() < 256 || modulus.size() > 1024 || exponent.empty() || exponent.size() > 8 || signature.size() != modulus.size())
        return false;
    const std::unique_ptr<BIGNUM, decltype(&BN_free)> n(BN_bin2bn(modulus.data(), static_cast<int>(modulus.size()), nullptr), BN_free);
    const std::unique_ptr<BIGNUM, decltype(&BN_free)> e(BN_bin2bn(exponent.data(), static_cast<int>(exponent.size()), nullptr),
                                                        BN_free);
    const std::unique_ptr<OSSL_PARAM_BLD, decltype(&OSSL_PARAM_BLD_free)> builder(OSSL_PARAM_BLD_new(), OSSL_PARAM_BLD_free);
    if (!n || !e || !builder || OSSL_PARAM_BLD_push_BN(builder.get(), OSSL_PKEY_PARAM_RSA_N, n.get()) != 1 ||
        OSSL_PARAM_BLD_push_BN(builder.get(), OSSL_PKEY_PARAM_RSA_E, e.get()) != 1)
        return false;
    const std::unique_ptr<OSSL_PARAM, decltype(&OSSL_PARAM_free)> params(OSSL_PARAM_BLD_to_param(builder.get()), OSSL_PARAM_free);
    const std::unique_ptr<EVP_PKEY_CTX, decltype(&EVP_PKEY_CTX_free)> context(EVP_PKEY_CTX_new_from_name(nullptr, "RSA", nullptr),
                                                                              EVP_PKEY_CTX_free);
    EVP_PKEY* raw_key = nullptr;
    if (!params || !context || EVP_PKEY_fromdata_init(context.get()) != 1 ||
        EVP_PKEY_fromdata(context.get(), &raw_key, EVP_PKEY_PUBLIC_KEY, params.get()) != 1)
        return false;
    const std::unique_ptr<EVP_PKEY, decltype(&EVP_PKEY_free)> public_key(raw_key, EVP_PKEY_free);
    const std::unique_ptr<EVP_MD_CTX, decltype(&EVP_MD_CTX_free)> digest(EVP_MD_CTX_new(), EVP_MD_CTX_free);
    return digest && EVP_DigestVerifyInit(digest.get(), nullptr, EVP_sha256(), nullptr, public_key.get()) == 1 &&
           EVP_DigestVerify(digest.get(), signature.data(), signature.size(), reinterpret_cast<const unsigned char*>(input.data()),
                            input.size()) == 1;
}

bool verify_p256_sha256(const std::vector<unsigned char>& key, const std::string& input, const std::vector<unsigned char>& signature) {
    if (key.size() != 65 || key[0] != 4 || signature.size() != 64)
        return false;
    const std::unique_ptr<OSSL_PARAM_BLD, decltype(&OSSL_PARAM_BLD_free)> builder(OSSL_PARAM_BLD_new(), OSSL_PARAM_BLD_free);
    if (!builder || OSSL_PARAM_BLD_push_utf8_string(builder.get(), OSSL_PKEY_PARAM_GROUP_NAME, "prime256v1", 0) != 1 ||
        OSSL_PARAM_BLD_push_octet_string(builder.get(), OSSL_PKEY_PARAM_PUB_KEY, key.data(), key.size()) != 1)
        return false;
    const std::unique_ptr<OSSL_PARAM, decltype(&OSSL_PARAM_free)> params(OSSL_PARAM_BLD_to_param(builder.get()), OSSL_PARAM_free);
    const std::unique_ptr<EVP_PKEY_CTX, decltype(&EVP_PKEY_CTX_free)> context(EVP_PKEY_CTX_new_from_name(nullptr, "EC", nullptr),
                                                                              EVP_PKEY_CTX_free);
    EVP_PKEY* raw_key = nullptr;
    // A point that is not on the curve is refused here.
    if (!params || !context || EVP_PKEY_fromdata_init(context.get()) != 1 ||
        EVP_PKEY_fromdata(context.get(), &raw_key, EVP_PKEY_PUBLIC_KEY, params.get()) != 1)
        return false;
    const std::unique_ptr<EVP_PKEY, decltype(&EVP_PKEY_free)> public_key(raw_key, EVP_PKEY_free);
    // OpenSSL reads r and s in DER.
    const std::unique_ptr<ECDSA_SIG, decltype(&ECDSA_SIG_free)> pair(ECDSA_SIG_new(), ECDSA_SIG_free);
    BIGNUM* r = BN_bin2bn(signature.data(), 32, nullptr);
    BIGNUM* s = BN_bin2bn(signature.data() + 32, 32, nullptr);
    if (!pair || !r || !s || ECDSA_SIG_set0(pair.get(), r, s) != 1) {
        BN_free(r);
        BN_free(s);
        return false;
    }
    std::array<unsigned char, 80> der{};
    unsigned char* end = der.data();
    const int size = i2d_ECDSA_SIG(pair.get(), nullptr);
    if (size <= 0 || static_cast<std::size_t>(size) > der.size() || i2d_ECDSA_SIG(pair.get(), &end) != size)
        return false;
    const std::unique_ptr<EVP_MD_CTX, decltype(&EVP_MD_CTX_free)> digest(EVP_MD_CTX_new(), EVP_MD_CTX_free);
    return digest && EVP_DigestVerifyInit(digest.get(), nullptr, EVP_sha256(), nullptr, public_key.get()) == 1 &&
           EVP_DigestVerify(digest.get(), der.data(), static_cast<std::size_t>(size),
                            reinterpret_cast<const unsigned char*>(input.data()), input.size()) == 1;
}

#endif

} // namespace nebula::util
