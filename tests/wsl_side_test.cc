#include "runtime/wsl_side.hpp"

#include <cstdio>
#include <cstdlib>

using namespace nebula::runtime::wsl;

static void check(bool condition, const char* what) {
    if (!condition) {
        std::fprintf(stderr, "FAIL: %s\n", what);
        std::exit(1);
    }
}

int main() {
    const auto folder = parse_folder("\\\\wsl$\\Ubuntu\\home\\me\\");
    check(folder && folder->distro == "Ubuntu" && folder->path == "/home/me", "a WSL folder");
    check(!parse_folder("C:\\work") && !parse_folder("\\\\server\\share") && !parse_folder("/home/me"), "others are not");
    check(windows_path({"Ubuntu", "/home/me"}) == "\\\\wsl.localhost\\Ubuntu\\home\\me", "as Windows names it");
    check(windows_path({"Ubuntu", "/mnt/c/a b"}) == "C:\\a b", "a drive");
    check(windows_path({"Ubuntu", "/mnt/data"}) == "\\\\wsl.localhost\\Ubuntu\\mnt\\data", "a disk of its own is no drive");
    check(linux_path("C:\\a b", "Ubuntu") == "/mnt/c/a b" && linux_path("C:\\", "Ubuntu") == "/mnt/c", "and back");
    check(linux_path("\\\\wsl.localhost\\ubuntu\\home", "Ubuntu") == "/home", "without regard to case");
    check(linux_path("\\\\wsl.localhost\\Debian\\home", "Ubuntu") == "\\\\wsl.localhost\\Debian\\home", "another distribution stays");
    // A computer without the other side starts programs as they are written.
    check(launch({"no-such-program"}, "/", {}).argv.front() == "no-such-program", "an unknown program");
    check(launch({"sh"}, "/", {{"PATH", "/opt"}}).argv.front() == "sh", "a PATH of its own");
    std::puts("PASS");
}
