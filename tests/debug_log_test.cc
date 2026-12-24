#include "cli/options.hpp"
#include "util/debug_log.hpp"

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>

namespace fs = std::filesystem;
using json = nebula::Json;

namespace {

void require(bool condition, const std::string& message) {
    if (condition)
        return;
    std::cerr << "FAIL: " << message << "\n";
    std::exit(1);
}

} // namespace

int main() {
    char program[] = "nubols";
    char debug[] = "--debug";
    char* argv[] = {program, debug};
    CliOptions options = parse_cli_options(2, argv);
    require(options.debug && options.error.empty(), "--debug is accepted by the CLI parser");
    require(!options.server_mode, "HTTP serving is opt-in");
    char serve[] = "--serve";
    char* serve_argv[] = {program, serve};
    require(parse_cli_options(2, serve_argv).server_mode, "--serve enables HTTP serving explicitly");

    const fs::path root = fs::temp_directory_path() / ("nubols-debug-log-test-" + std::to_string(std::rand()));
    fs::create_directories(root);
    const fs::path log_path = root / "nubols-debug.log";

    nebula::debug::initialize(log_path);
    require(nebula::debug::enabled(), "debug sink is enabled");
    nebula::debug::write(
        "test.event",
        {{"provider", "openai"}, {"api_key", "must-not-leak"}, {"nested", {{"access_token", "also-secret"}, {"attempt", 2}}}});
    nebula::debug::shutdown();

    std::ifstream input(log_path);
    std::string line;
    std::getline(input, line);
    json record = json::parse(line);
    require(record.value("event", "") == "test.event", "structured event is written");
    require(record.value("provider", "") == "openai", "ordinary diagnostic fields are retained");
    require(record.value("api_key", "") == "[redacted]" && record["nested"].value("access_token", "") == "[redacted]",
            "sensitive fields are recursively redacted");
    require(record["nested"].value("attempt", 0) == 2, "non-sensitive nested fields are retained");

    fs::remove_all(root);
    std::cout << "PASS: opt-in structured debug logging\n";
    return 0;
}
