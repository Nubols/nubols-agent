#pragma once
#include "httplib.h"

namespace nebula::http {
/// What the interface may send from another origin, as the desktop app does.
/// A method or header missing here fails there only, as "Failed to fetch".
inline void set_cors(httplib::Response& res) {
    res.set_header("Access-Control-Allow-Headers", "Authorization, Content-Type, If-Match");
    res.set_header("Access-Control-Allow-Methods", "GET, POST, PUT, PATCH, DELETE, OPTIONS");
}

} // namespace nebula::http
