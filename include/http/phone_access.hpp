#pragma once

#include "httplib.h"
#include "util/json.hpp"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <ctime>
#include <filesystem>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <vector>

namespace nebula::http {
using json = nebula::Json;

// Lets the user's own phones use the local runtime over their Tailscale
// network. Tailscale Serve forwards a private HTTPS address to the runtime's
// loopback port, so the runtime itself never listens beyond this computer.
//
// Each phone gets its own token, once, in exchange for a short-lived code the
// owner shows as a QR code. Only the token's hash is kept here. While it is
// off there is no thread, no program runs and no phone token is accepted.
class PhoneAccess {
public:
    explicit PhoneAccess(std::filesystem::path file);
    ~PhoneAccess();
    PhoneAccess(const PhoneAccess&) = delete;
    PhoneAccess& operator=(const PhoneAccess&) = delete;

    // The routes the owner manages it with, and the one a phone pairs with.
    void setup_routes(httplib::Server& server);
    // Publishes `port` if it was left on.
    void start(int port);
    // Withdraws the address: the port is free for any program afterwards.
    void stop();

    bool on() const {
        return on_.load();
    }
    // The page the phone app runs from, while this is on.
    bool origin_allowed(const std::string& origin) const;
    // The phone `token` belongs to, or "".
    std::string phone_of(const std::string& token);
    bool knows(const std::string& id) const;
    // Pairing, and what other computers this one connects to, are the owner's.
    static bool may_use(const std::string& path);

private:
    struct Phone {
        std::string id;
        std::string name;
        std::string hash;
        std::time_t added = 0;
        std::time_t seen = 0;
    };

    void load();
    bool save() const;
    json status() const;
    void turn(bool on);
    void finish_publishing();
    void publish();
    bool try_publish();
    void withdraw();
    void problem(const std::string& code, const std::string& message, const std::string& url = "");

    const std::filesystem::path file_;
    const std::string origin_;
    int port_ = 0;
    std::atomic<bool> on_{false};
    std::atomic<bool> stopping_{false};

    mutable std::mutex mutex_;
    std::condition_variable wake_;
    std::vector<Phone> phones_;
    std::string host_; // "pc.example.ts.net:7443" once published
    bool served_ = false;
    json problem_ = nullptr;
    std::string code_;
    std::chrono::steady_clock::time_point code_ends_;

    std::mutex turning_; // one switch at a time; owns the thread
    std::thread publisher_;
};

} // namespace nebula::http
