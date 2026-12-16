#include "cli/update.hpp"
#include "platform/process.hpp"
#include "platform/subprocess.hpp"

#include "embedded_installer.hpp"

#include <fstream>
#include <iostream>
#include <set>

namespace fs = std::filesystem;

namespace {

void print_update_help(std::ostream& out) {
    out << "Usage: nubols update [--check] [--version VERSION] [--rollback]\n"
           "       nubols update --from-source [--ref BRANCH_OR_TAG] [--repo GIT_URL]\n\n"
           "Updates this installation in place. Prebuilt installations download the\n"
           "latest release; source installations rebuild when their branch or tag moved.\n"
           "Configuration, credentials and conversations are never touched.\n\n"
           "  --check            Report whether an update is available; change nothing\n"
           "  --version VERSION  Install a specific prebuilt release\n"
           "  --rollback         Switch back to the previously installed version\n"
           "  --from-source      Build from source from now on\n"
           "  --prebuilt         Use prebuilt releases from now on\n"
           "  --ref, --repo      Source branch or tag, and Git repository\n"
           "  --base-url URL     Release hosting (default: https://nubols.com/releases/agent)\n";
}

} // namespace

std::optional<fs::path> managed_install_prefix(const fs::path& executable) {
    // <prefix>/lib/nubols/versions/<version>/nubols
    const fs::path version_dir = executable.parent_path();
    const fs::path versions = version_dir.parent_path();
    const fs::path store = versions.parent_path();
    if (executable.filename() != "nubols" || versions.filename() != "versions" || store.filename() != "nubols" ||
        store.parent_path().filename() != "lib")
        return std::nullopt;
    std::ifstream marker(store / "INSTALLATION");
    std::string line;
    if (!std::getline(marker, line) || line != "nubols-managed-v1")
        return std::nullopt;
    return store.parent_path().parent_path();
}

UpdateArguments parse_update_arguments(const std::vector<std::string>& arguments) {
    static const std::set<std::string> with_value = {"--version", "--ref", "--repo", "--base-url"};
    static const std::set<std::string> flags = {"--check", "--rollback", "--from-source", "--prebuilt"};
    UpdateArguments parsed;
    for (size_t i = 0; i < arguments.size(); ++i) {
        const std::string& arg = arguments[i];
        if (arg == "-h" || arg == "--help") {
            parsed.help = true;
        } else if (flags.count(arg)) {
            parsed.installer.push_back(arg);
        } else if (with_value.count(arg)) {
            if (i + 1 >= arguments.size() || arguments[i + 1].empty() || arguments[i + 1].rfind("--", 0) == 0) {
                parsed.error = arg + " requires a value";
                return parsed;
            }
            parsed.installer.push_back(arg);
            parsed.installer.push_back(arguments[++i]);
        } else {
            parsed.error = "unknown option for update: " + arg;
            return parsed;
        }
    }
    return parsed;
}

int run_update(int argc, char** argv) {
    const UpdateArguments arguments = parse_update_arguments(std::vector<std::string>(argv + 2, argv + argc));
    if (arguments.help) {
        print_update_help(std::cout);
        return 0;
    }
    if (!arguments.error.empty()) {
        std::cerr << "nubols: " << arguments.error << "\n\n";
        print_update_help(std::cerr);
        return 2;
    }
    const std::string executable = nebula::platform::executable_path();
    const auto prefix = managed_install_prefix(executable);
    if (!prefix) {
        std::cerr << "nubols: this nubols (" << (executable.empty() ? "unknown path" : executable)
                  << ") was not installed by the Nubols installer, so it cannot update itself.\n"
                     "Install a managed copy with:\n"
                     "  curl -fsSL https://nubols.com/install.sh | bash\n"
                     "In a source checkout, run: git pull && make -j nubols\n";
        return 1;
    }
    std::vector<std::string> command = {"/bin/sh",          "-c", kEmbeddedInstaller, "nubols-update", "--prefix", prefix->string(),
                                        "--non-interactive"};
    command.insert(command.end(), arguments.installer.begin(), arguments.installer.end());
    const int status = nebula::platform::run_interactive_command(command);
    if (status < 0) {
        std::cerr << "nubols: cannot start the installer\n";
        return 1;
    }
    return status;
}
