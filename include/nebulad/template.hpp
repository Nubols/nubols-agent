#pragma once
#include "util/json.hpp"
#include <map>
#include <string>

using json = nebula::Json;

// Flattens a JSON object into dot-notation string pairs.
// {"a": {"b": "v"}} → {"a.b": "v"}
std::map<std::string, std::string> flatten_json(const json& obj, const std::string& prefix = "");

// Replaces {{key}} and {{a.b.c}} placeholders in tmpl with values from vars.
// Unknown keys are left as-is.
std::string render_template(const std::string& tmpl, const std::map<std::string, std::string>& vars);

// Convenience: flatten obj then render.
std::string render_template(const std::string& tmpl, const json& obj);
