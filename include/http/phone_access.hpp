#pragma once

#include "http/phone_rules.hpp"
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
// Each phone makes its own key, which its browser never lets out, and hands in
// the public half with a short-lived code the owner shows as a QR code. It works
// only after the owner accepts the phone here: signing a number used once gets
// it a token that lasts minutes, kept in memory only. What a phone may do is in phone_rules. A
// phone unused for ten days is removed. While it is off there is no thread, no
// program runs and no phone token is accepted.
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
    // The page other devices use, while this is on.
    bool origin_allowed(const std::string& origin) const;
    struct Visitor {
        std::string id;
        PhoneGrant grant;
    };
    // The phone that sent this request, if it is one.
    std::optional<Visitor> visitor(const httplib::Request& request);
    // What a phone may do now, or nothing once it is removed.
    std::optional<PhoneGrant> grant_of(const std::string& id) const;
    // It came through the Tailscale address, not from this computer.
    static bool from_network(const httplib::Request& request);

private:
    struct Phone {
        std::string id;
        std::string name;
        std::string key; // public, base64
        std::time_t added = 0;
        std::time_t seen = 0;
        PhoneGrant grant;
        std::string login; // the Tailscale account it paired with
    };
    // A phone that used the code and waits for the owner's answer.
    struct Request {
        Phone phone;
        std::string number; // shown on both screens
        std::chrono::steady_clock::time_point ends;
    };

    // A question a phone answers with its key.
    struct Nonce {
        std::string id;
        std::string value;
        std::chrono::steady_clock::time_point ends;
    };
    // A token a phone uses for now.
    struct Session {
        std::string id;
        std::string hash;
        std::chrono::steady_clock::time_point ends;
    };

    void load();
    void remove_unused();
    bool save() const;
    json status();
    void turn(bool on);
    // The answer to a device that asks without a code, or why it may not.
    std::string account_refusal(const httplib::Request& request) const;
    void finish_publishing();
    void publish();
    bool try_publish();
    void withdraw();
    void problem(const std::string& code, const std::string& message, const std::string& url = "");

    const std::filesystem::path file_;
    const std::string origin_;
    int port_ = 0;
    std::atomic<bool> on_{false};
    // The owner's Cloud account lists this computer: a page there may ask to
    // connect without a code. The owner accepts it here all the same.
    std::atomic<bool> account_{false};
    std::atomic<bool> stopping_{false};

    mutable std::mutex mutex_;
    std::condition_variable wake_;
    std::string name_;         // what the owner calls this computer; empty for its Tailscale name
    std::string icon_, color_; // how the interface shows it; empty for its own choice
    std::vector<Phone> phones_;
    std::optional<Request> request_;
    std::vector<Nonce> nonces_;
    std::vector<Session> sessions_;
    std::string host_;  // "pc.example.ts.net:7443" once published
    std::string owner_; // the Tailscale account of this computer
    bool served_ = false;
    json problem_ = nullptr;
    std::string code_;
    std::chrono::steady_clock::time_point code_ends_;

    std::mutex turning_; // one switch at a time; owns the thread
    std::thread publisher_;
};

} // namespace nebula::http
