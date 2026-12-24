#pragma once

#include "util/json.hpp"

#include <cstddef>

struct ToolContext;

constexpr std::size_t DEFAULT_FILE_OUTPUT_BYTES = 100000;
constexpr std::size_t MAX_FILE_OUTPUT_BYTES = 200000;
constexpr std::size_t MAX_EDIT_FILE_BYTES = 10 * 1024 * 1024;

nebula::Json handle_read_file(const nebula::Json& args);
nebula::Json handle_read_file(const nebula::Json& args, const ToolContext& context);
nebula::Json handle_edit_file(const nebula::Json& args);
nebula::Json handle_edit_file(const nebula::Json& args, const ToolContext& context);
nebula::Json handle_search_files(const nebula::Json& args);
nebula::Json handle_search_files(const nebula::Json& args, const ToolContext& context);
nebula::Json handle_list_files(const nebula::Json& args);
nebula::Json handle_list_files(const nebula::Json& args, const ToolContext& context);
