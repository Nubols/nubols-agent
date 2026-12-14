#include "platform/file_watch.hpp"

// Uses the portable polling watcher on Windows.
namespace nebula::platform {

std::unique_ptr<FileWatcher> FileWatcher::create(std::string*) {
    return make_polling_file_watcher();
}

} // namespace nebula::platform
