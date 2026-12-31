#include "platform/sandbox.hpp"

// Windows does not have a Landlock equivalent wired yet, so sandbox mode is
// unavailable here rather than silently unenforced.
namespace nebula::platform {

bool sandbox_supported() {
    return false;
}

std::string sandbox_mechanism() {
    return "";
}

bool restrict_writes(const std::vector<WritablePath>&, std::string* error) {
    if (error)
        *error = "Sandbox is not available on Windows, so the command was not run. Use another security mode, or a folder in WSL";
    return false;
}

} // namespace nebula::platform
