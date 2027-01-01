#pragma once

#include <map>
#include <optional>
#include <string>
#include <vector>

// Windows and WSL as one Nubols: a single .nubols folder, in Windows, that a
// runtime on each side uses. This says on which side a session runs, and names
// folders as either side does. http/wsl_bridge.hpp connects the two runtimes.
namespace nebula::runtime::wsl {

struct Folder {
    std::string distro;
    std::string path; // as Linux names it
};
// The folder "\\wsl.localhost\Ubuntu\home\me" (or \\wsl$, or with /) names.
std::optional<Folder> parse_folder(const std::string& path);
// The reverse, with C:\ for /mnt/c.
std::string windows_path(const Folder& folder);
// A Windows path as programs in `distro` open it; others stay as they are.
std::string linux_path(const std::string& path, const std::string& distro);

bool valid_distro(const std::string& name);

// ── The side in WSL ──────────────────────────────────────────────────────────

// This runtime is the one in WSL, working for the one on Windows.
bool joined();
// Folders are saved as Windows names them, so both sides understand them.
std::string saved_path(const std::string& path);
std::string own_path(const std::string& path);

// ── The side on Windows ──────────────────────────────────────────────────────

// What the desktop app tells its runtime, kept in wsl.json.
struct Setup {
    std::string program; // the Linux program to start in WSL; empty without one
    std::string mode;    // "folder", "windows" or "wsl"
    std::string distro;  // of the mode "wsl"
    std::map<std::string, std::string> users, claude;
    // The user's Claude CLI in `distro`, when it is not where it is looked for.
    std::string claude_in(const std::string& distro) const;
};
Setup setup();
void remember_setup(const std::string& nubols_dir);

// The distribution where a session in this folder runs; empty when it is here.
std::string place(const std::string& folder);
// It runs elsewhere, on a disk that is not read from here: that would wake WSL.
bool out_of_reach(const std::string& folder);

// ── Programs either side has ─────────────────────────────────────────────────

struct Launch {
    std::vector<std::string> argv;
    std::map<std::string, std::string> env;
    std::string error; // why it cannot start
};
// How to start a program here, or on the other side when only that has it.
Launch launch(std::vector<std::string> argv, const std::string& cwd, std::map<std::string, std::string> env);

// For the side in WSL: Claude Code on Windows, for when WSL has none. Empty
// without it, and where everything runs in WSL.
std::string windows_claude();
// A program of Windows, started from WSL, sees only the variables named for it.
bool windows_program(const std::string& executable);
void share(std::map<std::string, std::string>& env);

// For the side on Windows: where each distribution in use has these programs.
struct Found {
    std::string distro, claude, antigravity, error;
};
std::optional<Found> look_in_wsl();

} // namespace nebula::runtime::wsl
