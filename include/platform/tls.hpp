#pragma once

// Operating-system TLS trust configuration for libcurl handles.
// On POSIX, libcurl uses the system CA bundle. On Windows with static mbedTLS,
// this loads root certificates once from the native Windows ROOT certificate
// store via CryptoAPI and attaches them with CURLOPT_CAINFO_BLOB.

namespace nebula::platform {

// `curl_handle` is a `CURL*` returned by `curl_easy_init()`.
void configure_curl_tls(void* curl_handle);

} // namespace nebula::platform
