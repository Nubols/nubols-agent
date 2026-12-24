#pragma once
#include "util/json.hpp"
#include <string>
namespace nebula::runtime {
// Trusted docs from this binary's source revision; loaded into context on demand.
nebula::Json documentation_index();
nebula::Json read_documentation(const std::string& topic);
} // namespace nebula::runtime
