#pragma once

#include "util/json.hpp"

#include <string>

using json = nebula::Json;

namespace nebula::json_io {

json load_json(const std::string& path, const json& fallback);
json load_object(const std::string& path);
json load_array(const std::string& path);

bool atomic_write_json(const std::string& path, const json& value, int indent = 2, int permissions = 0600);

// Tells the runtime log that saved state was damaged and what was done.
void report_damage(const std::string& message);

} // namespace nebula::json_io
