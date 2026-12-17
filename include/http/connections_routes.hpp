#pragma once

#include "httplib.h"

namespace nebula::http {
// The computers and Cloud this user connects to, shared by every frontend of
// the local runtime: /connections and /connections/cloud. Only the shared
// local runtime serves them; they hold this user's own access.
void setup_connections_routes(httplib::Server& server);
} // namespace nebula::http
