#pragma once

#include "http/admission.hpp"
#include "httplib.h"
#include "util/json.hpp"

#include <memory>
#include <optional>
#include <string>

// Sessions whose folder is inside WSL, for a runtime on Windows. A second
// runtime in that distribution holds and runs them; this one starts it when it
// is needed, passes the requests of those sessions on to it, and lists them
// with its own, so a frontend sees one runtime. docs/windows.md explains it.
//
// Chat names decide: a chat is in WSL once its folder was set there. Requests
// that name no chat go there with ?wsl=<distribution>.
namespace nebula::http::wsl {

// A phone that must be asked first sent this message: set on a passed-on request.
inline constexpr const char* kAsksFirst = "X-Nubols-Asks-First";

struct Folder {
    std::string distro;
    std::string path; // as Linux names it
};
// The folder "\\wsl.localhost\Ubuntu\home\me" (or \\wsl$, or with /) names.
std::optional<Folder> parse_folder(const std::string& path);
// The reverse, with C:\ for /mnt/c.
std::string windows_path(const Folder& folder);

// What the desktop app tells its runtime through the environment, kept for a
// runtime that is already running: the Linux program to start in WSL.
void remember_setup(const std::string& nebula_dir);
// Whether there is one, so WSL folders work.
bool available();

// Lists the sessions of a distribution that was in use and has no saved list.
void start();
void stop() noexcept;

// Answers `request` from WSL when it belongs there; false when it does not.
bool pass_on(const httplib::Request& request, httplib::Response& response, bool asks_first,
             const std::shared_ptr<StreamSlots>& streams);

// Adds the sessions in WSL to a list under `key`, and their runs.
void add_chats(nebula::Json& list, const char* key);
void add_search(nebula::Json& page, const std::string& query, int limit, int offset);
nebula::Json with_runs(nebula::Json own);
bool running();

} // namespace nebula::http::wsl
