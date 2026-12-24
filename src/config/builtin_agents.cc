#include "config/builtin_agents.hpp"
#include "configurer_profile.hpp"
#include "default_profile.hpp"
#include "nubols_instructions.hpp"
#include "util/crypto.hpp"
#include <cstring>

namespace {
AgentDef bundled(const char* content, const std::string& name, const std::string& stem) {
    auto profile = parse_agent_md(content);
    profile.name = name;
    profile.source_file = "bundled:" + stem;
    unsigned char revision[nebula::util::kSha256DigestLength];
    nebula::util::sha256(content, std::strlen(content), revision);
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

const char* bundled_instructions() {
    return kNubolsInstructions;
}

const char* bundled_default_markdown() {
    return kDefaultProfile;
}
