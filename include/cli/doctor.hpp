#pragma once

#include "cli/options.hpp"
#include "util/json.hpp"

// One diagnostic line of `nubols doctor`. Status is ok, warn, fail or off
// (not configured, which is not a problem). Details never contain secrets:
// credentials are reported by where they come from, never by value.
struct DoctorCheck {
    std::string section;
    std::string name;
    std::string status;
    std::string detail;
};

// Runs every check. Network checks (Ollama, OpenRouter, OpenCode Go) use short
// timeouts and run in parallel, so the whole report takes a few seconds.
std::vector<DoctorCheck> run_doctor_checks();

nebula::Json doctor_json(const std::vector<DoctorCheck>& checks);

// Prints the report and returns 1 when any check failed, else 0.
int run_doctor(const CliOptions& options);
