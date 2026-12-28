#include "http/phone_access.hpp"

#include "http/response.hpp"
#include "http/security.hpp"
#include "platform/fs.hpp"
#include "platform/subprocess.hpp"
#include "util/crypto.hpp"
#include "util/debug_log.hpp"

#include <algorithm>
#include <cstdlib>
#include <fstream>
#include <utility>

namespace nebula::http {
namespace {
namespace fs = std::filesystem;
using namespace std::chrono_literals;

// Not 443, 8443 or 10000, the ports Tailscale Funnel can open to the internet:
// this address stays inside the user's own network whatever they set up there.
constexpr const char* kHttpsPort = "7443";
constexpr auto kCodeLasts = 5min;
constexpr std::size_t kMaxPhones = 20;

std::string app_origin() {
    // For development and self-hosted copies of the phone app.
    const char* other = std::getenv("NUBOLS_PHONE_APP");
    return other && *other ? other : "https://my.nubols.com";
}

std::string hash_of(const std::string& token) {
    unsigned char digest[nebula::util::kSha256DigestLength];
    if (!nebula::util::sha256(token.data(), token.size(), digest))
        return "";
    static constexpr char hex[] = "0123456789abcdef";
    std::string out;
    for (const unsigned char byte : digest) {
        out.push_back(hex[byte >> 4]);
        out.push_back(hex[byte & 0x0f]);
    }
    return out;
}

bool same(const std::string& left, const std::string& right) {
    if (left.size() != right.size() || left.empty())
        return false;
    unsigned char difference = 0;
    for (std::size_t i = 0; i < left.size(); ++i)
        difference |= static_cast<unsigned char>(left[i] ^ right[i]);
    return difference == 0;
}

// What a phone calls itself, fit to show in a list.
std::string clean_name(const std::string& name) {
    std::string out;
    for (const char c : name) {
        const auto byte = static_cast<unsigned char>(c);
        // Stop only where a character starts: half of one is not valid text.
        if (out.size() >= 60 && (byte & 0xc0) != 0x80)
            break;
        if (byte >= 32 && byte != 127)
            out.push_back(c);
    }
    return out.empty() ? "Phone" : out;
}

std::string tailscale_program() {
    if (const char* chosen = std::getenv("NUBOLS_TAILSCALE"); chosen && *chosen)
        return chosen;
    if (nebula::platform::executable_on_path("tailscale"))
        return "tailscale";
    for (const char* path : {
             "/mnt/c/Program Files/Tailscale/tailscale.exe", // WSL: Tailscale runs on Windows
             "C:\\Program Files\\Tailscale\\tailscale.exe",
             "/Applications/Tailscale.app/Contents/MacOS/Tailscale",
         }) {
        std::error_code ec;
        if (fs::exists(path, ec))
            return path;
    }
    return "";
}

void reply(httplib::Response& res, int status, const json& body) {
    set_cors(res);
    res.status = status;
    res.set_header("Cache-Control", "no-store");
    res.set_content(body.dump(), "application/json");
}

std::string text(const json& body, const char* key) {
    return body.is_object() && body.contains(key) && body[key].is_string() ? body[key].get<std::string>() : "";
}
} // namespace

PhoneAccess::PhoneAccess(fs::path file)
    : file_(std::move(file))
    , origin_(app_origin()) {
    load();
}

PhoneAccess::~PhoneAccess() {
    stop();
}

void PhoneAccess::load() {
    std::ifstream input(file_);
    if (!input.is_open())
        return;
    const json saved = json::parse(input, nullptr, false);
    if (!saved.is_object())
        return;
    if (saved.contains("phones") && saved["phones"].is_array())
        for (const auto& entry : saved["phones"])
            if (!text(entry, "id").empty() && text(entry, "hash").size() == 64)
                phones_.push_back({text(entry, "id"), text(entry, "name"), text(entry, "hash"),
                                   static_cast<std::time_t>(entry.value("added", 0LL)),
                                   static_cast<std::time_t>(entry.value("seen", 0LL))});
    on_ = saved.value("on", false);
}

// With mutex_ held.
bool PhoneAccess::save() const {
    json phones = json::array();
    for (const auto& phone : phones_)
        phones.push_back({{"id", phone.id},
                          {"name", phone.name},
                          {"hash", phone.hash},
                          {"added", static_cast<long long>(phone.added)},
                          {"seen", static_cast<long long>(phone.seen)}});
    const std::string bytes = json{{"on", on_.load()}, {"phones", phones}}.dump() + "\n";
    return nebula::platform::atomic_write_file(
        file_.string(),
        [&](const std::function<bool(const char*, std::size_t)>& sink) {
            return sink(bytes.data(), bytes.size());
        },
        0600);
}

json PhoneAccess::status() const {
    std::lock_guard<std::mutex> lock(mutex_);
    json phones = json::array();
    for (const auto& phone : phones_)
        phones.push_back({{"id", phone.id},
                          {"name", phone.name},
                          {"added", static_cast<long long>(phone.added)},
                          {"seen", static_cast<long long>(phone.seen)}});
    return {{"on", on_.load()}, {"ready", !host_.empty()}, {"problem", problem_}, {"phones", phones}};
}

void PhoneAccess::problem(const std::string& code, const std::string& message, const std::string& url) {
    std::lock_guard<std::mutex> lock(mutex_);
    problem_ = {{"code", code}, {"message", message}, {"url", url}};
    host_.clear();
}

bool PhoneAccess::try_publish() {
    const std::string program = tailscale_program();
    if (program.empty()) {
        problem("not_installed", "Tailscale is not installed on this computer.", "https://tailscale.com/download");
        return false;
    }
    const auto run = [&](std::vector<std::string> args) {
        args.insert(args.begin(), program);
        nebula::platform::SubprocessOptions options;
        options.argv = std::move(args);
        options.stdin_null = true;
        options.stdout_pipe = true;
        options.merge_stderr_to_stdout = true;
        return nebula::platform::run_command_capture(options, {}, 15000, 1024 * 1024, [this] {
            return stopping_.load() || !on_.load();
        });
    };

    const auto state = run({"status", "--json"});
    // Warnings may come before the JSON.
    const auto begin = state.stdout_data.find('{');
    const json info = begin == std::string::npos ? json() : json::parse(state.stdout_data.substr(begin), nullptr, false);
    if (!info.is_object()) {
        problem("not_running", "Tailscale is not running on this computer. Open it and sign in.");
        return false;
    }
    if (text(info, "BackendState") != "Running") {
        problem("signed_out", "Tailscale is not connected on this computer. Open it and sign in.");
        return false;
    }
    std::string name = info.contains("Self") ? text(info["Self"], "DNSName") : "";
    if (!name.empty() && name.back() == '.')
        name.pop_back();
    if (name.empty()) {
        problem("no_name", "Tailscale gave this computer no name. Turn on MagicDNS in its admin page.",
                "https://login.tailscale.com/admin/dns");
        return false;
    }

    {
        // From here on the address may exist, even if the program is stopped.
        std::lock_guard<std::mutex> lock(mutex_);
        served_ = true;
    }
    const auto served =
        run({"serve", "--bg", "--yes", std::string("--https=") + kHttpsPort, "http://127.0.0.1:" + std::to_string(port_)});
    if (served.exit_code != 0) {
        // The first time, it names a page to allow HTTPS on and waits.
        std::string url;
        if (const auto at = served.stdout_data.find("https://login.tailscale.com/"); at != std::string::npos)
            url = served.stdout_data.substr(at, served.stdout_data.find_first_of(" \t\r\n", at) - at);
        if (!url.empty())
            problem("needs_approval", "Allow HTTPS for your Tailscale network, once. This page continues by itself.", url);
        else
            problem("failed", "Tailscale could not open the address: " + clean_name(served.stdout_data.substr(0, 400)));
        return false;
    }
    std::lock_guard<std::mutex> lock(mutex_);
    host_ = name + ":" + kHttpsPort;
    problem_ = nullptr;
    nebula::debug::write("phone.published", {{"port", port_}});
    return true;
}

// Runs on its own thread, only until the address is up.
void PhoneAccess::publish() {
    while (!stopping_ && on_ && !try_publish()) {
        std::unique_lock<std::mutex> lock(mutex_);
        wake_.wait_for(lock, 5s, [this] {
            return stopping_.load() || !on_.load();
        });
    }
}

void PhoneAccess::finish_publishing() {
    { std::lock_guard<std::mutex> lock(mutex_); }
    wake_.notify_all();
    if (publisher_.joinable())
        publisher_.join();
}

void PhoneAccess::withdraw() {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        code_.clear();
        problem_ = nullptr;
        host_.clear();
        if (!std::exchange(served_, false))
            return;
    }
    nebula::platform::SubprocessOptions options;
    options.argv = {tailscale_program(), "serve", std::string("--https=") + kHttpsPort, "off"};
    options.stdin_null = true;
    options.stdout_pipe = true;
    options.merge_stderr_to_stdout = true;
    const auto done = nebula::platform::run_command_capture(options, {}, 5000, 64 * 1024);
    nebula::debug::write("phone.withdrawn", {{"status", done.exit_code}});
}

void PhoneAccess::turn(bool on) {
    std::lock_guard<std::mutex> turning(turning_);
    if (stopping_ || on == on_)
        return;
    on_ = on;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        save();
    }
    finish_publishing();
    if (on)
        publisher_ = std::thread([this] {
            publish();
        });
    else
        withdraw();
}

void PhoneAccess::start(int port) {
    std::lock_guard<std::mutex> turning(turning_);
    port_ = port;
    if (on_)
        publisher_ = std::thread([this] {
            publish();
        });
}

void PhoneAccess::stop() {
    stopping_ = true;
    std::lock_guard<std::mutex> turning(turning_);
    finish_publishing();
    withdraw();
}

bool PhoneAccess::origin_allowed(const std::string& origin) const {
    return on_ && origin == origin_;
}

std::string PhoneAccess::phone_of(const std::string& token) {
    if (!on_ || token.empty())
        return "";
    const std::string hash = hash_of(token);
    std::lock_guard<std::mutex> lock(mutex_);
    for (auto& phone : phones_) {
        if (!same(phone.hash, hash))
            continue;
        const auto now = std::time(nullptr);
        const bool stale = now - phone.seen >= 3600;
        phone.seen = now;
        if (stale)
            save();
        return phone.id;
    }
    return "";
}

bool PhoneAccess::knows(const std::string& id) const {
    std::lock_guard<std::mutex> lock(mutex_);
    return on_ && std::any_of(phones_.begin(), phones_.end(), [&](const Phone& phone) {
               return phone.id == id;
           });
}

bool PhoneAccess::may_use(const std::string& path) {
    return path.rfind("/phone-access", 0) != 0 && path.rfind("/connections", 0) != 0;
}

void PhoneAccess::setup_routes(httplib::Server& server) {
    server.Get("/phone-access", [this](const httplib::Request&, httplib::Response& res) {
        reply(res, 200, status());
    });

    server.Put("/phone-access", [this](const httplib::Request& req, httplib::Response& res) {
        const auto body = json::parse(req.body, nullptr, false);
        if (!body.is_object() || !body.contains("on") || !body["on"].is_boolean())
            return reply(res, 400, {{"error", "on must be true or false."}});
        turn(body["on"].get<bool>());
        reply(res, 200, status());
    });

    // A new code replaces the last one.
    server.Post("/phone-access/code", [this](const httplib::Request&, httplib::Response& res) {
        const std::string code = random_http_token().substr(0, 32);
        std::unique_lock<std::mutex> lock(mutex_);
        if (!on_ || host_.empty() || code.empty()) {
            lock.unlock();
            return reply(res, 409, {{"error", "Phone access is not ready."}});
        }
        code_ = code;
        code_ends_ = std::chrono::steady_clock::now() + kCodeLasts;
        // After the #, so the browser never sends it to the site.
        const std::string link = origin_ + "/#pair=" + host_ + "/" + code;
        lock.unlock();
        reply(res, 200, {{"link", link}, {"seconds", std::chrono::duration_cast<std::chrono::seconds>(kCodeLasts).count()}});
    });

    // The only route that takes no token (see install_http_security).
    server.Post("/phone-access/claim", [this](const httplib::Request& req, httplib::Response& res) {
        const auto body = json::parse(req.body, nullptr, false);
        const std::string token = random_http_token();
        const std::string id = random_http_token().substr(0, 12);
        const std::string hash = hash_of(token);
        std::unique_lock<std::mutex> lock(mutex_);
        if (!on_ || !same(code_, text(body, "code")) || std::chrono::steady_clock::now() >= code_ends_) {
            lock.unlock();
            return reply(res, 403, {{"error", "This code was used or has expired. Show a new one on your computer."}});
        }
        if (phones_.size() >= kMaxPhones || token.empty() || id.empty() || hash.empty()) {
            lock.unlock();
            return reply(res, 409, {{"error", "Remove a phone on your computer first."}});
        }
        code_.clear();
        const auto now = std::time(nullptr);
        phones_.push_back({id, clean_name(text(body, "name")), hash, now, now});
        if (!save()) {
            phones_.pop_back();
            lock.unlock();
            return reply(res, 500, {{"error", "Your computer could not save this phone."}});
        }
        lock.unlock();
        nebula::debug::write("phone.paired", {{"phone", id}});
        reply(res, 200, {{"token", token}});
    });

    server.Delete(R"(/phone-access/phones/([0-9a-f]+))", [this](const httplib::Request& req, httplib::Response& res) {
        const std::string id = req.matches[1];
        std::unique_lock<std::mutex> lock(mutex_);
        const auto found = std::find_if(phones_.begin(), phones_.end(), [&](const Phone& phone) {
            return phone.id == id;
        });
        if (found == phones_.end()) {
            lock.unlock();
            return reply(res, 404, {{"error", "No such phone."}});
        }
        const Phone removed = *found;
        phones_.erase(found);
        // Not saved, it would be back after a restart: say so instead.
        if (!save()) {
            phones_.push_back(removed);
            lock.unlock();
            return reply(res, 500, {{"error", "Could not save the change."}});
        }
        lock.unlock();
        nebula::debug::write("phone.removed", {{"phone", id}});
        reply(res, 200, status());
    });
}

} // namespace nebula::http
