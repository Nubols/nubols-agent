#pragma once

#include <iosfwd>
#include <string>

enum class BatchOutputFormat { Text, Json, Jsonl };

struct CliOptions {
    BatchOutputFormat batch_output = BatchOutputFormat::Text;
    bool batch_output_set = false;
    bool server_mode = false;
    bool client_mode = false;
    bool batch_mode = false;
    bool auto_approve = false;
    int batch_timeout = 1800;
    int batch_max_requests = 100;
    double batch_max_cost = 0;
    bool batch_limits_set = false;
    std::string batch_prompt;
    std::string security_mode;
    bool continue_chat = false;
    bool configurer = false;
    bool debug = false;
    bool help = false;
    bool version = false;
    bool doctor = false;

    std::string agent_name;
    std::string runtime_target;
    std::string workspace_root;
    std::string nebula_dir;
    std::string error;
};

CliOptions parse_cli_options(int argc, char** argv);

void print_cli_help(std::ostream& out, const std::string& program_name);
