#include "config/builtin_agents.hpp"
#include "configurer_profile.hpp"
#include "default_profile.hpp"
#include <cstring>
#include <openssl/sha.h>

namespace {
AgentDef bundled(const char* content, const std::string& name, const std::string& stem) {
    auto profile = parse_agent_md(content);
    profile.name = name;
    profile.source_file = "bundled:" + stem;
    unsigned char revision[SHA256_DIGEST_LENGTH];
    SHA256(reinterpret_cast<const unsigned char*>(content), std::strlen(content), revision);
    profile.source_revision.assign(reinterpret_cast<const char*>(revision), sizeof(revision));
    return profile;
}
} // namespace

AgentDef bundled_configurer() {
    return bundled(kConfigurerProfile, "configurer", "configurer");
}

AgentDef bundled_default() {
    return bundled(kDefaultProfile, "Default", "default");
}

const char* bundled_default_markdown() {
    return kDefaultProfile;
}
