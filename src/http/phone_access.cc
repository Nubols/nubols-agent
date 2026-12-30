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

constexpr auto kNonceLasts = 1min;
constexpr auto kSessionLasts = 15min;
constexpr std::size_t kMaxNonces = 64;
constexpr std::size_t kMaxSessions = 8; // of one device: its open tabs

// The page other devices use. Another one is for development.
std::string app_origin() {
    const char* other = std::getenv("NUBOLS_CLOUD_URL");
    return other && *other ? other : "https://nubols.com";
}

std::vector<unsigned char> decoded(const std::string& base64) {
    const auto bytes = nebula::util::base64_decode_bytes(base64.data(), base64.size());
    return bytes ? std::vector<unsigned char>(bytes->begin(), bytes->end()) : std::vector<unsigned char>();
}

bool is_key(const std::string& base64) {
    const auto bytes = base64.size() == 88 ? decoded(base64) : std::vector<unsigned char>();
    return bytes.size() == 65 && bytes[0] == 4;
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

// An icon or color, by the name the interface knows it by; empty for its own choice.
bool is_look(const std::string& name) {
    return name.size() <= 24 && std::all_of(name.begin(), name.end(), [](char c) {
               return c >= 'a' && c <= 'z';
           });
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
    if (body.contains("terminal")) {
        if (!body["terminal"].is_boolean())
            return false;
        grant.terminal = body["terminal"].get<bool>();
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
    return {{"level", phone_level_name(grant.level)},
            {"sessions", grant.chats ? json(*grant.chats) : json(nullptr)},
            {"terminal", grant.terminal}};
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
            if (!text(entry, "id").empty() && is_key(text(entry, "key"))) {
                Phone phone{text(entry, "id"),
                            text(entry, "name"),
                            text(entry, "key"),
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
    for (const auto& [key, value] : {std::pair{"icon", &icon_}, std::pair{"color", &color_}})
        if (const std::string kept = text(saved, key); is_look(kept))
            *value = kept;
}

// With mutex_ held.
bool PhoneAccess::save() const {
    json phones = json::array();
    for (const auto& phone : phones_) {
        json entry = grant_json(phone.grant);
        entry["id"] = phone.id;
        entry["name"] = phone.name;
        entry["key"] = phone.key;
        entry["login"] = phone.login;
        entry["added"] = static_cast<long long>(phone.added);
        entry["seen"] = static_cast<long long>(phone.seen);
        phones.push_back(std::move(entry));
    }
    const std::string bytes =
        json{{"on", on_.load()}, {"account", account_.load()}, {"name", name_}, {"icon", icon_}, {"color", color_}, {"phones", phones}}
            .dump() +
        "\n";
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
    json out = {
        {"on", on_.load()},           {"ready", !host_.empty()}, {"problem", problem_}, {"phones", phones}, {"request", nullptr},
        {"account", account_.load()}, {"host", host_},           {"name", name_},       {"icon", icon_},    {"color", color_}};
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
        nonces_.clear();
        sessions_.clear();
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

// With mutex_ held.
std::string PhoneAccess::account_refusal(const httplib::Request& request) const {
    if (!on_ || !account_ || request.get_header_value("Origin") != origin_)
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
    const auto session = std::find_if(sessions_.begin(), sessions_.end(), [&](const Session& entry) {
        return same(entry.hash, hash);
    });
    if (session == sessions_.end() || std::chrono::steady_clock::now() >= session->ends)
        return std::nullopt;
    for (auto& phone : phones_) {
        // Of no use from another Tailscale account.
        if (phone.id != session->id || (!phone.login.empty() && phone.login != login_of(request)))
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
        const bool look = given("icon") || given("color");
        for (const char* key : {"icon", "color"})
            if (given(key) && (!body[key].is_string() || !is_look(text(body, key))))
                return reply(res, 400, {{"error", "icon and color must be names in lowercase letters."}});
        if ((!given("on") && !given("account") && !given("name") && !look) || (given("name") && !body["name"].is_string()) ||
            (given("on") && !body["on"].is_boolean()) || (given("account") && !body["account"].is_boolean()))
            return reply(res, 400, {{"error", "on and account must be true or false, and name a text."}});
        if (given("account") || given("name") || look) {
            std::unique_lock<std::mutex> lock(mutex_);
            const bool before = account_;
            const std::string named = name_, icon = icon_, color = color_;
            if (given("account"))
                account_ = body["account"].get<bool>();
            if (given("name"))
                name_ = clean_name(text(body, "name"), "");
            if (given("icon"))
                icon_ = text(body, "icon");
            if (given("color"))
                color_ = text(body, "color");
            if (!save()) {
                account_ = before;
                name_ = named;
                icon_ = icon;
                color_ = color;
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
        const std::string link = origin_ + "/app?c=" + std::to_string(fresh) + "#pair=" + host_ + "/" + code;
        lock.unlock();
        reply(res, 200, {{"link", link}, {"seconds", std::chrono::duration_cast<std::chrono::seconds>(kCodeLasts).count()}});
    });

    // A device asks to be let in, with its public key: by the code, or without
    // one from the owner's account. This route and the next take no token (see
    // install_http_security).
    server.Post("/phone-access/claim", [this](const httplib::Request& req, httplib::Response& res) {
        const auto body = json::parse(req.body, nullptr, false);
        const std::string key = text(body, "key");
        if (!is_key(key))
            return reply(res, 400, {{"error", "This page is out of date. Reload it."}});
        const std::string id = random_http_token().substr(0, 12);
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
        if (phones_.size() >= kMaxPhones || id.empty() || number.empty()) {
            lock.unlock();
            return reply(res, 409, {{"error", "Remove a device on your computer first."}});
        }
        if (!by_account)
            code_.clear();
        const auto now = std::time(nullptr);
        request_ = Request{{id, clean_name(text(body, "name")), key, now, now, {}, login_of(req)},
                           number,
                           std::chrono::steady_clock::now() + kCodeLasts};
        lock.unlock();
        nebula::debug::write("phone.asked", {{"phone", id}});
        reply(res, 200, {{"id", id}, {"number", number}});
    });

    // {"id"} says whether the owner accepted the device, with a number used once.
    // {"id", "nonce", "signature"} proves it holds its key, for a token that
    // lasts minutes: the browser never lets the key itself out.
    server.Post("/phone-access/session", [this](const httplib::Request& req, httplib::Response& res) {
        const auto body = json::parse(req.body, nullptr, false);
        const std::string id = text(body, "id");
        const std::string nonce = text(body, "nonce");
        const std::string fresh = random_http_token();
        const auto now = std::chrono::steady_clock::now();
        std::unique_lock<std::mutex> lock(mutex_);
        remove_unused();
        const auto phone = std::find_if(phones_.begin(), phones_.end(), [&](const Phone& entry) {
            return entry.id == id && (entry.login.empty() || entry.login == login_of(req));
        });
        if (phone == phones_.end()) {
            const bool waiting = request_ && request_->phone.id == id;
            lock.unlock();
            return waiting ? reply(res, 200, {{"accepted", false}})
                           : reply(res, 403, {{"error", "Your computer does not accept this device."}});
        }
        nonces_.erase(std::remove_if(nonces_.begin(), nonces_.end(),
                                     [&](const Nonce& entry) {
                                         return now >= entry.ends;
                                     }),
                      nonces_.end());
        if (nonce.empty()) {
            if (nonces_.size() >= kMaxNonces)
                nonces_.erase(nonces_.begin());
            nonces_.push_back({id, fresh, now + kNonceLasts});
            lock.unlock();
            return reply(res, 200, {{"accepted", true}, {"nonce", fresh}});
        }
        const auto asked = std::find_if(nonces_.begin(), nonces_.end(), [&](const Nonce& entry) {
            return entry.id == id && same(entry.value, nonce);
        });
        // The address is part of it: another computer cannot pass the question on.
        const std::string signed_text = "nubols remote access\n" + host_ + "\n" + nonce;
        const bool known = asked != nonces_.end();
        if (known)
            nonces_.erase(asked);
        if (!known || fresh.empty() ||
            !nebula::util::verify_p256_sha256(decoded(phone->key), signed_text, decoded(text(body, "signature")))) {
            lock.unlock();
            return reply(res, 401, {{"error", "Could not confirm this device. Try again."}});
        }
        sessions_.erase(std::remove_if(sessions_.begin(), sessions_.end(),
                                       [&](const Session& entry) {
                                           return now >= entry.ends;
                                       }),
                        sessions_.end());
        const auto of_device = [&](const Session& entry) {
            return entry.id == id;
        };
        if (static_cast<std::size_t>(std::count_if(sessions_.begin(), sessions_.end(), of_device)) >= kMaxSessions)
            sessions_.erase(std::find_if(sessions_.begin(), sessions_.end(), of_device));
        sessions_.push_back({id, hash_of(fresh), now + kSessionLasts});
        lock.unlock();
        reply(res, 200, {{"token", fresh}, {"seconds", std::chrono::duration_cast<std::chrono::seconds>(kSessionLasts).count()}});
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

    // {"level": "view"|"ask"|"full", "sessions": null | [names], "terminal": bool, "name": text}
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
            return reply(res, 400, {{"error", "Invalid level, sessions or terminal."}});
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
        const std::string computer = name_, icon = icon_, color = color_;
        lock.unlock();
        reply(res, 200,
              {{"level", phone_level_name(phone->grant.level)},
               {"every_session", !phone->grant.chats},
               {"terminal", phone->grant.terminal},
               {"settings", phone->grant.may_configure()},
               {"computer", computer},
               {"icon", icon},
               {"color", color}});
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
