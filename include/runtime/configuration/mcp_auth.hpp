#pragma once
#include "util/json.hpp"
#include <string>
namespace nebula::runtime {
// Returned events contain browser URLs/status only, never tokens or PKCE secrets.
nebula::Json begin_mcp_authorization(const std::string& name, const nebula::Json& config, const std::string& redirect_uri,
                                     const std::string& challenge = "");
nebula::Json complete_mcp_authorization(const std::string& state, const std::string& code);
void cancel_mcp_authorization(const std::string& state);
std::string mcp_access_token(const nebula::Json& config, bool refresh = false, const std::string& rejected_token = "");
void note_mcp_authorization(const std::string& name, const nebula::Json& config, long status, const std::string& challenge);
std::string canonical_mcp_resource(const std::string& url);
} // namespace nebula::runtime
