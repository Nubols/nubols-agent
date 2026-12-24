#include "runtime/execution/steering.hpp"

#include <mutex>
#include <set>

namespace nebula::runtime {
namespace {
std::mutex mutex;
std::set<std::string> pending;
std::vector<SteeringSource>& sources() {
    static std::vector<SteeringSource> registered;
    return registered;
}
} // namespace

void add_steering_source(SteeringSource source) {
    std::lock_guard lock(mutex);
    sources().push_back(std::move(source));
}

void announce_steering(const std::string& chat) {
    std::lock_guard lock(mutex);
    pending.insert(chat);
}

bool steering_pending(const std::string& chat) {
    std::lock_guard lock(mutex);
    return pending.count(chat) > 0;
}

std::vector<nebula::Json> take_steering_messages(const std::string& chat) {
    std::vector<SteeringSource> current;
    {
        std::lock_guard lock(mutex);
        current = sources();
        pending.erase(chat);
    }
    std::vector<nebula::Json> out;
    for (const auto& source : current)
        for (auto& message : source(chat))
            out.push_back(std::move(message));
    return out;
}

} // namespace nebula::runtime
