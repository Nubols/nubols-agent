#include "cli/shared_runtime.hpp"
#include "cli/runtime_host.hpp"
#include "platform/fs.hpp"
#include "platform/process.hpp"
#include "runtime/paths.hpp"
#include "runtime/runtime_info.hpp"
#include "runtime/wsl_side.hpp"

#include <chrono>
#include <cstdlib>
#include <fstream>
#include <iostream>
#include <optional>
#include <stdexcept>
#include <thread>

namespace fs = std::filesystem;
using nebula::Json;
using nebula::client::Endpoint;
using nebula::client::RuntimeClient;

namespace {
// Long enough for a first start, which loads skills and MCP servers.
constexpr auto kStartLimit = std::chrono::seconds(30);

// Where a runtime for `root` keeps its address: apart from it in WSL, where
// Windows' own runtime uses the same root.
fs::path state_of(const fs::path& root) {
    const char* own = std::getenv("NUBOLS_STATE_DIR");
    return own && *own ? fs::path(own) : root;
}

fs::path endpoint_file(const fs::path& root) {
    return state_of(root) / "runtime.json";
}

fs::path start_log(const fs::path& root) {
    return state_of(root) / "logs" / "shared-runtime.log";
}

// The runtime runtime.json names, if it answers to its token.
std::optional<Endpoint> answering(const fs::path& root) {
    std::ifstream input(endpoint_file(root));
    if (!input)
        return std::nullopt;
    const auto details = json::parse(input, nullptr, false);
    if (!details.is_object() || !details.contains("port") || !details["port"].is_number_integer() || !details.contains("token") ||
        !details["token"].is_string())
        return std::nullopt;
    Endpoint endpoint;
    endpoint.host = details.value("host", "127.0.0.1");
    endpoint.port = details["port"];
    endpoint.token = details["token"];
    if (endpoint.host != "127.0.0.1" || endpoint.port <= 0 || endpoint.port > 65535 || endpoint.token.empty())
        return std::nullopt;
    try {
        const auto info = RuntimeClient(endpoint).get("/runtime/capabilities");
        if (info.value("name", "") != "nubols" || info.value("api_version", "") != nebula::runtime::kApiVersion)
            return std::nullopt;
    } catch (const std::exception&) {
        return std::nullopt;
    }
    return endpoint;
}

// Whether the running runtime is another copy the desktop app keeps beside this
// one, in runtimes/<hash>/: the app was updated. Other programs, such as a
// terminal's own nubols, share whichever runs.
bool other_copy_runs(const fs::path& root) {
    std::ifstream input(endpoint_file(root));
    const auto details = json::parse(input, nullptr, false);
    if (!details.is_object() || !details.contains("executable") || !details["executable"].is_string())
        return false;
    const fs::path theirs(details["executable"].get<std::string>()), ours(nebula::platform::executable_path());
    const auto copies = ours.parent_path().parent_path();
    return copies.filename() == "runtimes" && theirs.parent_path().parent_path() == copies &&
           theirs.parent_path() != ours.parent_path();
}

// Asks it to end, which it does unless a frontend or a turn uses it.
bool retire(const Endpoint& endpoint) {
    try {
        RuntimeClient(endpoint).post("/runtime/retire", json::object());
        return true;
    } catch (const std::exception&) {
        return false;
    }
}

std::string log_tail(const fs::path& root) {
    std::ifstream input(start_log(root));
    std::string line, last;
    while (std::getline(input, line))
        if (!line.empty())
            last = line;
    return last;
}

// Starts the runtime in a session of its own, so the terminal's Ctrl+C and
// hangup do not reach it, and it outlives whoever started it.
long long spawn(const fs::path& root) {
    const std::string exe = nebula::platform::executable_path();
    if (exe.empty())
        throw std::runtime_error("Cannot find the nubols program to start the runtime");
    const char* workspace = std::getenv("NUBOLS_WORKSPACE_ROOT");
    std::string home = nebula::runtime::wsl::joined() && workspace ? workspace : nebula::platform::home_dir();
    if (home.empty() || !fs::is_directory(home))
        home = fs::path(home).root_path().string();
    std::error_code ec;
    fs::create_directories(start_log(root).parent_path(), ec);
    std::cout.flush();
    std::cerr.flush();
    const auto pid = nebula::platform::spawn_detached(
        {exe, "--internal-shared-runtime", "--nubols-dir", root.string(), "--workspace", home}, home, start_log(root).string());
    if (pid < 0)
        throw std::runtime_error("Cannot start the runtime");
    return pid;
}
} // namespace

bool share_local_runtime() {
    const char* value = std::getenv("NUBOLS_PRIVATE_RUNTIME");
    return !(value && std::string(value) == "1") && nebula::platform::shares_local_runtime();
}

fs::path shared_runtime_root(const CliOptions& cli) {
    return nebula::runtime::resolve_nebula_dir(cli.nebula_dir);
}

Endpoint ensure_shared_runtime(const CliOptions& cli) {
    const fs::path root = shared_runtime_root(cli);
    std::error_code ec;
    fs::create_directories(root, ec);
    const auto deadline = std::chrono::steady_clock::now() + kStartLimit;
    bool retired = false;
    long long started = -1; // the runtime this call started, while it starts
    while (std::chrono::steady_clock::now() < deadline) {
        if (auto endpoint = answering(root)) {
            if (!retired && other_copy_runs(root) && retire(*endpoint)) {
                retired = true;
                // Its port closes last: wait for it, not for a second one to fail.
                for (int i = 0; i < 100 && fs::exists(endpoint_file(root), ec); ++i)
                    std::this_thread::sleep_for(std::chrono::milliseconds(50));
                continue;
            }
            return *endpoint;
        }
        if (started < 0)
            started = spawn(root);
        else if (const int status = nebula::platform::detached_exit_status(started); status >= 0) {
            // Another start won the race: wait for its endpoint.
            if (status != kSharedRuntimeAlreadyRunning) {
                const auto reason = log_tail(root);
                throw std::runtime_error("The local runtime stopped while starting" + (reason.empty() ? "." : ": " + reason));
            }
            started = -1;
            std::this_thread::sleep_for(std::chrono::milliseconds(200));
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }
    throw std::runtime_error("The local runtime did not start within 30 seconds. See " + start_log(root).string());
}

struct SharedRuntimeLease::Impl {
    long long held = -1;
};

SharedRuntimeLease::SharedRuntimeLease(const Endpoint& endpoint)
    : impl_(std::make_unique<Impl>()) {
    const std::string request = "GET /runtime/attach HTTP/1.1\r\nHost: 127.0.0.1:" + std::to_string(endpoint.port) +
                                "\r\nAuthorization: Bearer " + endpoint.token + "\r\n\r\n";
    impl_->held = nebula::platform::hold_loopback_request(endpoint.port, request);
    if (impl_->held < 0)
        throw std::runtime_error("Cannot hold the local runtime");
}

SharedRuntimeLease::~SharedRuntimeLease() {
    nebula::platform::release_held_request(impl_->held);
}

int attach_local_runtime(const CliOptions& cli) {
    Endpoint endpoint;
    try {
        std::error_code ec;
        fs::create_directories(shared_runtime_root(cli), ec);
        nebula::runtime::wsl::remember_setup(shared_runtime_root(cli).string());
        endpoint = ensure_shared_runtime(cli);
    } catch (const std::exception& error) {
        std::cout << json{{"api_version", nebula::runtime::kApiVersion}, {"error", error.what()}}.dump() << "\n" << std::flush;
        return 1;
    }
    SharedRuntimeLease lease(endpoint);
    std::cout << json{{"api_version", nebula::runtime::kApiVersion},
                      {"host", endpoint.host},
                      {"port", endpoint.port},
                      {"token", endpoint.token},
                      {"nubols_dir", shared_runtime_root(cli).string()}}
                     .dump()
              << "\n"
              << std::flush;
    // The host holds the lease for as long as it keeps this open.
    char ch = 0;
    while (std::cin.get(ch)) {
    }
    return 0;
}
