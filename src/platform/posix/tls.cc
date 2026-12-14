#include "platform/tls.hpp"

namespace nebula::platform {

void configure_curl_tls(void* /*curl_handle*/) {
    // POSIX builds use libcurl's configured system CA bundle.
}

} // namespace nebula::platform
