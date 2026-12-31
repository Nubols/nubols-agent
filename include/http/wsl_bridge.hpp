#pragma once

#include "http/admission.hpp"
#include "httplib.h"
#include "util/json.hpp"

#include <memory>
#include <optional>
#include <string>

// The runtime on Windows, for sessions that run in WSL. A second runtime in that
// distribution runs them with the same .nubols folder; this one starts it when
// it is needed and passes the requests of those sessions on to it, so a frontend
// sees one runtime. runtime/wsl_side.hpp says which sessions; docs/windows.md
// explains it.
//
// Requests that name no chat go there with ?wsl=<distribution>.
namespace nebula::http::wsl {

// A phone that must be asked first sent this message: set on a passed-on request.
inline constexpr const char* kAsksFirst = "X-Nubols-Asks-First";

void start();
void stop() noexcept;
// What the runtime in WSL also answers.
void setup_routes(httplib::Server& server);

// Answers `request` from WSL when it belongs there; false when it does not.
bool pass_on(const httplib::Request& request, httplib::Response& response, bool asks_first,
             const std::shared_ptr<StreamSlots>& streams);

// Adds what runs in WSL, also to the rows of a list of chats under `chats`.
nebula::Json with_runs(nebula::Json own, const char* chats = nullptr);
bool running();

} // namespace nebula::http::wsl
