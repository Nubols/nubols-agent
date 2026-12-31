#pragma once

#include <string>
#include <vector>

namespace nebula::platform {

// Whether the desktop app asked for it: it is a Windows package, and what it
// starts would be kept from the rest of Windows (outside_package.cc).
bool start_outside_wanted();

// spawn_detached, through a program the desktop starts. A HANDLE to the new
// process, or null when Explorer did not answer.
void* start_outside(const std::vector<std::string>& argv, const std::string& cwd, const std::string& error_log);

} // namespace nebula::platform
