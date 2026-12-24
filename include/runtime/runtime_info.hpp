#pragma once

#include "util/json.hpp"

using json = nebula::Json;

namespace nebula::runtime {

inline constexpr const char* kName = "nubols";
extern const char* const kVersion;
inline constexpr const char* kApiVersion = "1";

json version_json();
json capabilities_json();
json external_metadata_json();
std::string external_system_context();

bool ready();
void set_ready(bool value);
json liveness_json();
json readiness_json();

} // namespace nebula::runtime
