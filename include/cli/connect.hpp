#pragma once

// The two ends of a terminal connection over OpenSSH.
struct CliOptions;
int local_terminal(const CliOptions& cli);
int client_terminal(const CliOptions& cli);
int connect_terminal(int argc, char** argv);
int serve_terminal();
int manage_connections(int argc, char** argv);
