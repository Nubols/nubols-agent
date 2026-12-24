#pragma once
#include "config/agent_md.hpp"
#include "util/json.hpp"
#include <functional>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
namespace nebula::runtime {
enum class DocumentFailure { Invalid, Conflict, Precondition, Io };
class DocumentError : public std::runtime_error {
public:
    DocumentFailure failure;
    DocumentError(DocumentFailure kind, const std::string& message)
        : std::runtime_error(message)
        , failure(kind) {}
};
struct ConfigurationDocument {
    std::string content, revision, path;
    bool exists = false;
};
// Edits target the nearest writable capability directory, matching discovery.
// Missing documents have revision "missing"; every save requires the revision
// captured when the editor loaded its document.
ConfigurationDocument read_configuration_document(const std::string& kind, const std::string& name, const std::string& cwd = "");
ConfigurationDocument save_configuration_document(const std::string& kind, const std::string& name, const std::string& content,
                                                  const std::string& expected_revision, const std::string& cwd = "");
bool delete_configuration_document(const std::string& kind, const std::string& name, const std::string& expected_revision,
                                   const std::string& cwd = "");
// Changes Default's frontmatter (model, effort, security) in the file that
// supplies it, creating ~/.nubols/agents/default.md from the built-in profile.
void update_default_agent(const std::function<void(AgentDef&)>& mutate, const std::string& cwd = "");
struct ConfigurationEntry {
    nebula::Json value;
    std::string revision, path;
    bool exists = false;
    std::string shared_revision;
};
ConfigurationEntry read_configuration_entry(const std::string& kind, const std::string& name, const std::string& cwd = "");
ConfigurationEntry save_configuration_entry(const std::string& kind, const std::string& name, const nebula::Json& value,
                                            const std::string& expected_revision, const std::string& cwd = "");
bool delete_configuration_entry(const std::string& kind, const std::string& name, const std::string& expected_revision,
                                const std::string& cwd = "");

// File tools use this adapter after their own workspace/security checks.
// Exact before-content (nullopt for creation) is checked under the same sidecar
// lock as HTTP editing. Returns false for an ordinary, non-configuration file.
bool is_configuration_file(const std::string& path);
bool commit_configuration_file(const std::string& path, std::optional<std::string_view> before, const std::string& after,
                               const std::string& cwd = "");

} // namespace nebula::runtime
