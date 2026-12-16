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
        *error = "sandbox mode is not available on Windows";
    return false;
}

} // namespace nebula::platform
