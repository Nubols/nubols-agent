#include "platform/tls.hpp"

#ifndef WIN32_LEAN_AND_MEAN
#    define WIN32_LEAN_AND_MEAN
#endif
// windows.h first: wincrypt.h depends on it.
#include <windows.h>

#include <wincrypt.h>

#include <curl/curl.h>

#include <mutex>
#include <string>

namespace nebula::platform {
namespace {

const std::string& windows_root_ca_pem() {
    static std::once_flag once;
    static std::string pem;
    std::call_once(once, [] {
        HCERTSTORE store = CertOpenSystemStoreW(0, L"ROOT");
        if (!store)
            return;
        PCCERT_CONTEXT cert = nullptr;
        while ((cert = CertEnumCertificatesInStore(store, cert)) != nullptr) {
            if (cert->dwCertEncodingType != X509_ASN_ENCODING || !cert->pbCertEncoded || cert->cbCertEncoded == 0)
                continue;
            DWORD pem_len = 0;
            if (!CryptBinaryToStringA(cert->pbCertEncoded, cert->cbCertEncoded, CRYPT_STRING_BASE64HEADER | CRYPT_STRING_NOCR, nullptr,
                                      &pem_len) ||
                pem_len == 0)
                continue;
            const std::size_t base = pem.size();
            pem.resize(base + static_cast<std::size_t>(pem_len));
            if (CryptBinaryToStringA(cert->pbCertEncoded, cert->cbCertEncoded, CRYPT_STRING_BASE64HEADER | CRYPT_STRING_NOCR,
                                     pem.data() + base, &pem_len)) {
                pem.resize(base + static_cast<std::size_t>(pem_len));
                if (!pem.empty() && pem.back() != '\n')
                    pem.push_back('\n');
            } else {
                pem.resize(base);
            }
        }
        CertCloseStore(store, 0);
    });
    return pem;
}

} // namespace

void configure_curl_tls(void* curl_handle) {
    if (!curl_handle)
        return;
    const std::string& ca_pem = windows_root_ca_pem();
    if (ca_pem.empty())
        return;
    struct curl_blob blob {};
    blob.data = const_cast<char*>(ca_pem.data());
    blob.len = ca_pem.size();
    blob.flags = CURL_BLOB_NOCOPY;
    curl_easy_setopt(static_cast<CURL*>(curl_handle), CURLOPT_CAINFO_BLOB, &blob);
}

} // namespace nebula::platform
