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
constexpr std::time_t kUnusedLasts = 10 * 24 * 3600;
constexpr std::size_t kMaxChosen = 1000;

std::string app_origin() {
    // For development and self-hosted copies of the phone app.
    const char* other = std::getenv("NUBOLS_PHONE_APP");
    return other && *other ? other : "https://my.nubols.com";
}

// Where the owner's Cloud account is open in a browser.
bool cloud_origin(const std::string& origin) {
    const char* other = std::getenv("NUBOLS_CLOUD_URL");
    if (other && *other)
        return origin == other;
    return origin == "https://nubols.com" || origin == "https://app.nubols.com";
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

// A device's name, fit to show in a list.
std::string clean_name(const std::string& name, const char* otherwise = "Phone") {
    std::string out;
    for (const char c : name) {
        const auto byte = static_cast<unsigned char>(c);
        // Stop only where a character starts: half of one is not valid text.
        if (out.size() >= 60 && (byte & 0xc0) != 0x80)
            break;
        if (byte >= 32 && byte != 127)
            out.push_back(c);
    }
    return out.find_first_not_of(' ') == std::string::npos ? otherwise : out;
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

// Two digits by two: easy to compare at a glance.
std::string random_number() {
    unsigned char bytes[2];
    if (!nebula::util::random_bytes(bytes, sizeof(bytes)))
        return "";
    const std::string digits = std::to_string(10000 + ((bytes[0] << 8 | bytes[1]) % 10000));
    return digits.substr(1, 2) + " " + digits.substr(3);
}

std::string text(const json& body, const char* key) {
    return body.is_object() && body.contains(key) && body[key].is_string() ? body[key].get<std::string>() : "";
}

std::string bearer_of(const httplib::Request& request) {
    const std::string value = request.get_header_value("Authorization");
    return value.rfind("Bearer ", 0) == 0 ? value.substr(7) : "";
}

// Set by Tailscale itself, which drops one the visitor sends.
std::string login_of(const httplib::Request& request) {
    return request.get_header_value("Tailscale-User-Login");
}

// Reads what the owner chose into `grant`. False when it makes no sense.
bool read_grant(const json& body, PhoneGrant& grant) {
    if (!body.is_object())
        return false;
    if (body.contains("level")) {
        const auto level = parse_phone_level(text(body, "level"));
        if (!level)
            return false;
        grant.level = *level;
    }
    if (!body.contains("sessions"))
        return true;
    if (body["sessions"].is_null()) {
        grant.chats.reset();
        return true;
    }
    if (!body["sessions"].is_array() || body["sessions"].size() > kMaxChosen)
        return false;
    std::vector<std::string> chosen;
    for (const auto& chat : body["sessions"]) {
        if (!chat.is_string())
            return false;
        chosen.push_back(chat.get<std::string>());
    }
    grant.chats = std::move(chosen);
    return true;
}

json grant_json(const PhoneGrant& grant) {
    return {{"level", phone_level_name(grant.level)}, {"sessions", grant.chats ? json(*grant.chats) : json(nullptr)}};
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
            if (!text(entry, "id").empty() && text(entry, "hash").size() == 64) {
                Phone phone{text(entry, "id"),
                            text(entry, "name"),
                            text(entry, "hash"),
                            static_cast<std::time_t>(entry.value("added", 0LL)),
                            static_cast<std::time_t>(entry.value("seen", 0LL)),
                            {},
                            text(entry, "login")};
                // Damaged choices must not open anything.
                if (!read_grant(entry, phone.grant))
                    phone.grant = {PhoneLevel::View, std::vector<std::string>{}};
                phones_.push_back(std::move(phone));
            }
    on_ = saved.value("on", false);
    account_ = saved.value("account", false);
    name_ = clean_name(text(saved, "name"), "");
}

// With mutex_ held.
bool PhoneAccess::save() const {
    json phones = json::array();
    for (const auto& phone : phones_) {
        json entry = grant_json(phone.grant);
        entry["id"] = phone.id;
        entry["name"] = phone.name;
        entry["hash"] = phone.hash;
        entry["login"] = phone.login;
        entry["added"] = static_cast<long long>(phone.added);
        entry["seen"] = static_cast<long long>(phone.seen);
        phones.push_back(std::move(entry));
    }
    const std::string bytes =
        json{{"on", on_.load()}, {"account", account_.load()}, {"name", name_}, {"phones", phones}}.dump() + "\n";
    return nebula::platform::atomic_write_file(
        file_.string(),
        [&](const std::function<bool(const char*, std::size_t)>& sink) {
            return sink(bytes.data(), bytes.size());
        },
        0600);
}

// With mutex_ held.
void PhoneAccess::remove_unused() {
    const auto now = std::time(nullptr);
    const auto unused = std::remove_if(phones_.begin(), phones_.end(), [&](const Phone& phone) {
        return now - phone.seen >= kUnusedLasts;
    });
    if (unused != phones_.end()) {
        phones_.erase(unused, phones_.end());
        save();
    }
    if (request_ && std::chrono::steady_clock::now() >= request_->ends)
        request_.reset();
}

json PhoneAccess::status() {
    std::lock_guard<std::mutex> lock(mutex_);
    remove_unused();
    json phones = json::array();
    for (const auto& phone : phones_) {
        json entry = grant_json(phone.grant);
        entry["id"] = phone.id;
        entry["name"] = phone.name;
        entry["added"] = static_cast<long long>(phone.added);
        entry["seen"] = static_cast<long long>(phone.seen);
        phones.push_back(std::move(entry));
    }
    json out = {{"on", on_.load()},   {"ready", !host_.empty()},    {"problem", problem_}, {"phones", phones},
                {"request", nullptr}, {"account", account_.load()}, {"host", host_},       {"name", name_}};
    if (request_)
        out["request"] = {{"name", request_->phone.name}, {"number", request_->number}};
    return out;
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

    std::string owner;
    if (info["Self"].contains("UserID") && info.contains("User") && info["User"].is_object()) {
        const std::string id = info["Self"]["UserID"].dump();
        if (info["User"].contains(id))
            owner = text(info["User"][id], "LoginName");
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
    owner_ = owner;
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
        request_.reset();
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
    return on_ && (origin == origin_ || (account_ && cloud_origin(origin)));
}

// With mutex_ held.
std::string PhoneAccess::account_refusal(const httplib::Request& request) const {
    if (!on_ || !account_ || !cloud_origin(request.get_header_value("Origin")))
        return "Show a code on your computer to connect this device.";
    // Others may share the network: only the owner's own devices can ask.
    if (owner_.empty() || login_of(request) != owner_)
        return "Sign in to Tailscale on this device with the same account as on your computer.";
    return "";
}

bool PhoneAccess::from_network(const httplib::Request& request) {
    return request.has_header("X-Forwarded-For") || request.has_header("X-Forwarded-Host") ||
           request.has_header("Tailscale-User-Login");
}

std::optional<PhoneAccess::Visitor> PhoneAccess::visitor(const httplib::Request& request) {
    const std::string token = bearer_of(request);
    if (!on_ || token.empty())
        return std::nullopt;
    const std::string hash = hash_of(token);
    std::lock_guard<std::mutex> lock(mutex_);
    remove_unused();
    for (auto& phone : phones_) {
        // A copied token is of no use from another Tailscale account.
        if (!same(phone.hash, hash) || (!phone.login.empty() && phone.login != login_of(request)))
            continue;
        const auto now = std::time(nullptr);
        const bool stale = now - phone.seen >= 3600;
        phone.seen = now;
        if (stale)
            save();
        return Visitor{phone.id, phone.grant};
    }
    return std::nullopt;
}

std::optional<PhoneGrant> PhoneAccess::grant_of(const std::string& id) const {
    std::lock_guard<std::mutex> lock(mutex_);
    if (on_)
        for (const auto& phone : phones_)
            if (phone.id == id)
                return phone.grant;
    return std::nullopt;
}

void PhoneAccess::setup_routes(httplib::Server& server) {
    server.Get("/phone-access", [this](const httplib::Request&, httplib::Response& res) {
        reply(res, 200, status());
    });

    server.Put("/phone-access", [this](const httplib::Request& req, httplib::Response& res) {
        const auto body = json::parse(req.body, nullptr, false);
        const auto given = [&](const char* key) {
            return body.is_object() && body.contains(key);
        };
        if ((!given("on") && !given("account") && !given("name")) || (given("name") && !body["name"].is_string()) ||
            (given("on") && !body["on"].is_boolean()) || (given("account") && !body["account"].is_boolean()))
            return reply(res, 400, {{"error", "on and account must be true or false, and name a text."}});
        if (given("account") || given("name")) {
            std::unique_lock<std::mutex> lock(mutex_);
            const bool before = account_;
            const std::string named = name_;
            if (given("account"))
                account_ = body["account"].get<bool>();
            if (given("name"))
                name_ = clean_name(text(body, "name"), "");
            if (!save()) {
                account_ = before;
                name_ = named;
                lock.unlock();
                return reply(res, 500, {{"error", "Could not save the change."}});
            }
        }
        if (given("on"))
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
        // After the #, so the browser never sends it to the site. The part before
        // it is new each time: a browser with that address already open, or an
        // old copy of it, would otherwise show that instead of loading the page.
        const auto fresh = std::chrono::system_clock::now().time_since_epoch() / std::chrono::milliseconds(1);
        const std::string link = origin_ + "/?c=" + std::to_string(fresh) + "#pair=" + host_ + "/" + code;
        lock.unlock();
        reply(res, 200, {{"link", link}, {"seconds", std::chrono::duration_cast<std::chrono::seconds>(kCodeLasts).count()}});
    });

    // The only route that takes no token (see install_http_security). The code
    // gets a phone its token and a number; asking again with that token says
    // whether the owner accepted it.
    server.Post("/phone-access/claim", [this](const httplib::Request& req, httplib::Response& res) {
        const auto body = json::parse(req.body, nullptr, false);
        if (const std::string asked = hash_of(text(body, "token")); !text(body, "token").empty()) {
            std::unique_lock<std::mutex> lock(mutex_);
            remove_unused();
            const bool waiting = request_ && same(request_->phone.hash, asked);
            const bool accepted = std::any_of(phones_.begin(), phones_.end(), [&](const Phone& phone) {
                return same(phone.hash, asked);
            });
            lock.unlock();
            if (!waiting && !accepted)
                return reply(res, 403, {{"error", "Your computer did not accept this device."}});
            return reply(res, 200, {{"accepted", accepted}});
        }
        const std::string token = random_http_token();
        const std::string id = random_http_token().substr(0, 12);
        const std::string hash = hash_of(token);
        const std::string number = random_number();
        std::unique_lock<std::mutex> lock(mutex_);
        remove_unused();
        const bool by_account = body.is_object() && !body.contains("code");
        if (const std::string refusal = by_account ? account_refusal(req) : ""; !refusal.empty()) {
            lock.unlock();
            return reply(res, 403, {{"error", refusal}});
        }
        if (!by_account && (!on_ || !same(code_, text(body, "code")) || std::chrono::steady_clock::now() >= code_ends_)) {
            lock.unlock();
            return reply(res, 403, {{"error", "This code was used or has expired. Show a new one on your computer."}});
        }
        if (phones_.size() >= kMaxPhones || token.empty() || id.empty() || hash.empty() || number.empty()) {
            lock.unlock();
            return reply(res, 409, {{"error", "Remove a phone on your computer first."}});
        }
        if (!by_account)
            code_.clear();
        const auto now = std::time(nullptr);
        request_ = Request{{id, clean_name(text(body, "name")), hash, now, now, {}, login_of(req)},
                           number,
                           std::chrono::steady_clock::now() + kCodeLasts};
        lock.unlock();
        nebula::debug::write("phone.asked", {{"phone", id}});
        reply(res, 200, {{"token", token}, {"number", number}});
    });

    // The owner's answer to the phone that is waiting.
    server.Post("/phone-access/answer", [this](const httplib::Request& req, httplib::Response& res) {
        const auto body = json::parse(req.body, nullptr, false);
        PhoneGrant grant;
        if (!body.is_object() || !body.contains("accept") || !body["accept"].is_boolean() || !read_grant(body, grant))
            return reply(res, 400, {{"error", "accept must be true or false."}});
        std::unique_lock<std::mutex> lock(mutex_);
        remove_unused();
        // By its number, so a late click never accepts another one.
        if (!request_ || request_->number != text(body, "number")) {
            lock.unlock();
            return reply(res, 409, {{"error", "This phone is no longer waiting. Show a new code."}});
        }
        Phone phone = std::move(request_->phone);
        request_.reset();
        if (body["accept"].get<bool>()) {
            phone.grant = grant;
            phones_.push_back(phone);
            if (!save()) {
                phones_.pop_back();
                lock.unlock();
                return reply(res, 500, {{"error", "Could not save this phone."}});
            }
        }
        lock.unlock();
        nebula::debug::write("phone.answered", {{"phone", phone.id}, {"accepted", body["accept"]}});
        reply(res, 200, status());
    });

    // {"level": "view"|"ask"|"full", "sessions": null | [names], "name": text}
    server.Put(R"(/phone-access/phones/([0-9a-f]+))", [this](const httplib::Request& req, httplib::Response& res) {
        const auto body = json::parse(req.body, nullptr, false);
        std::unique_lock<std::mutex> lock(mutex_);
        const auto found = std::find_if(phones_.begin(), phones_.end(), [&](const Phone& phone) {
            return phone.id == req.matches[1].str();
        });
        if (found == phones_.end()) {
            lock.unlock();
            return reply(res, 404, {{"error", "No such phone."}});
        }
        const PhoneGrant before = found->grant;
        const std::string named = found->name;
        PhoneGrant after = before;
        if (!read_grant(body, after)) {
            lock.unlock();
            return reply(res, 400, {{"error", "Invalid level or sessions."}});
        }
        found->grant = after;
        found->name = clean_name(text(body, "name"), named.c_str());
        if (!save()) {
            found->grant = before;
            found->name = named;
            lock.unlock();
            return reply(res, 500, {{"error", "Could not save the change."}});
        }
        lock.unlock();
        reply(res, 200, status());
    });

    // A phone's own: what it may do, and leaving.
    server.Get("/phone-access/self", [this](const httplib::Request& req, httplib::Response& res) {
        const auto phone = visitor(req);
        if (!phone)
            return reply(res, 404, {{"error", "Not a phone."}});
        std::unique_lock<std::mutex> lock(mutex_);
        const std::string computer = name_;
        lock.unlock();
        reply(res, 200,
              {{"level", phone_level_name(phone->grant.level)}, {"every_session", !phone->grant.chats}, {"computer", computer}});
    });
    server.Delete("/phone-access/self", [this](const httplib::Request& req, httplib::Response& res) {
        const auto phone = visitor(req);
        if (!phone)
            return reply(res, 404, {{"error", "Not a phone."}});
        std::unique_lock<std::mutex> lock(mutex_);
        phones_.erase(std::remove_if(phones_.begin(), phones_.end(),
                                     [&](const Phone& entry) {
                                         return entry.id == phone->id;
                                     }),
                      phones_.end());
        const bool saved = save();
        lock.unlock();
        reply(res, saved ? 200 : 500, {{"ok", saved}});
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
