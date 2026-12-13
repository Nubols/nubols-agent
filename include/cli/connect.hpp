#pragma once

// The two ends of a terminal connection over OpenSSH.
int connect_terminal(int argc, char** argv);
int serve_terminal();
int manage_connections(int argc, char** argv);
