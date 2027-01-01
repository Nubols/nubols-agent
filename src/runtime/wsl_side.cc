#include "runtime/wsl_side.hpp"
#include "platform/fs.hpp"
#include "platform/process.hpp"
#include "platform/subprocess.hpp"
#include "runtime/paths.hpp"
#include "util/json_io.hpp"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <mutex>
#include <sstream>

namespace nebula::runtime::wsl {
namespace {
using json = nebula::Json;

std::string env_value(const char* name) {
    const char* value = std::getenv(name);
    return value ? value : "";
}
std::string lowered(std::string text) {
    std::transform(text.begin(), text.end(), text.begin(), [](unsigned char c) {
        return static_cast<char>(std::tolower(c));
    });
    return text;
}
std::string slashes(std::string path) {
    std::replace(path.begin(), path.end(), '\\', '/');
    return path;
}
bool on_drive(const std::string& path) {
    return path.size() >= 2 && std::isalpha(static_cast<unsigned char>(path[0])) && path[1] == ':';
}

// Asked for every session of a list, and it hardly ever changes.
std::vector<std::string> distributions() {
    static std::mutex mutex;
    static std::vector<std::string> names;
    static std::chrono::steady_clock::time_point read_at;
    std::lock_guard<std::mutex> lock(mutex);
    const auto now = std::chrono::steady_clock::now();
    if (read_at == std::chrono::steady_clock::time_point{} || now - read_at > std::chrono::seconds(10)) {
        names = nebula::platform::wsl_distributions();
        read_at = now;
    }
    return names;
}

std::string text(const json& object, const char* key) {
    return object.is_object() && object.contains(key) && object[key].is_string() ? object[key].get<std::string>() : "";
}
std::map<std::string, std::string> texts(const json& object, const char* key) {
    std::map<std::string, std::string> out;
    if (object.is_object() && object.contains(key) && object[key].is_object())
        for (const auto& entry : object[key].items())
            if (entry.value().is_string())
                out[entry.key()] = entry.value().get<std::string>();
    return out;
}
} // namespace

bool valid_distro(const std::string& name) {
    return !name.empty() && name.size() <= 128 && name.front() != '-' &&
           name.find_first_not_of("ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789._- ") == std::string::npos;
}

std::optional<Folder> parse_folder(const std::string& path) {
    const std::string plain = slashes(path), lower = lowered(plain);
    for (const std::string prefix : {"//wsl.localhost/", "//wsl$/"}) {
        if (lower.rfind(prefix, 0) != 0)
            continue;
        const auto end = std::min(plain.find('/', prefix.size()), plain.size());
        Folder folder{plain.substr(prefix.size(), end - prefix.size()), plain.substr(end)};
        if (!valid_distro(folder.distro))
            return std::nullopt;
        // Windows ignores case in the name; WSL lists the right one.
        for (const auto& known : distributions())
            if (lowered(known) == lowered(folder.distro))
                folder.distro = known;
        while (folder.path.size() > 1 && folder.path.back() == '/')
            folder.path.pop_back();
        if (folder.path.empty())
            folder.path = "/";
        return folder;
    }
    return std::nullopt;
}

std::string windows_path(const Folder& folder) {
    std::string path = folder.path;
    std::string out;
    if (path.size() >= 6 && path.rfind("/mnt/", 0) == 0 && std::isalpha(static_cast<unsigned char>(path[5])) &&
        (path.size() == 6 || path[6] == '/')) {
        out = std::string(1, static_cast<char>(std::toupper(static_cast<unsigned char>(path[5])))) + ":";
        path = path.size() == 6 ? "/" : path.substr(6);
    } else {
        out = "//wsl.localhost/" + folder.distro;
    }
    out += path;
    std::replace(out.begin(), out.end(), '/', '\\');
    return out;
}

std::string linux_path(const std::string& path, const std::string& distro) {
    if (const auto folder = parse_folder(path))
        return lowered(folder->distro) == lowered(distro) ? folder->path : path;
    if (!on_drive(path))
        return path;
    std::string rest = slashes(path.substr(2));
    while (!rest.empty() && rest.back() == '/')
        rest.pop_back();
    return "/mnt/" + lowered(path.substr(0, 1)) + (rest.empty() || rest.front() == '/' ? "" : "/") + rest;
}

bool joined() {
    static const bool yes = valid_distro(env_value("NUBOLS_WSL_SIDE"));
    return yes;
}
std::string saved_path(const std::string& path) {
    return joined() && !path.empty() && path.front() == '/' ? windows_path({env_value("NUBOLS_WSL_SIDE"), path}) : path;
}
std::string own_path(const std::string& path) {
    return joined() ? linux_path(path, env_value("NUBOLS_WSL_SIDE")) : path;
}

Setup setup() {
    if (joined())
        return {};
    static std::mutex mutex;
    static Setup last;
    static std::string read_from;
    static nebula::platform::FileStamp read_stamp;
    const std::string file = (nebula_root() / "wsl.json").string();
    std::lock_guard<std::mutex> lock(mutex);
    nebula::platform::FileStamp stamp;
    if (!nebula::platform::stat_file_stamp(file, stamp)) {
        read_from.clear();
        return {};
    }
    if (read_from == file && read_stamp == stamp)
        return last;
    const json saved = nebula::json_io::load_object(file);
    last = {text(saved, "runtime"), text(saved, "mode"), text(saved, "distro"), texts(saved, "users"), texts(saved, "claude")};
    if (last.mode == "wsl" ? !valid_distro(last.distro) : last.mode != "windows")
        last.mode = "folder";
    read_from = file;
    read_stamp = stamp;
    return last;
}

void remember_setup(const std::string& nubols_dir) {
    const std::string program = env_value("NUBOLS_WSL_RUNTIME");
    if (program.empty() || joined())
        return;
    const std::string file = nubols_dir + "/wsl.json";
    json saved = nebula::json_io::load_object(file);
    const json before = saved;
    saved["runtime"] = program;
    const std::string mode = env_value("NUBOLS_WSL_MODE"), distro = env_value("NUBOLS_WSL_DISTRO");
    saved["mode"] = mode.empty() ? "folder" : mode;
    if (valid_distro(distro)) {
        saved["distro"] = distro;
        for (const auto& [key, value] :
             {std::pair{"users", env_value("NUBOLS_WSL_USER")}, std::pair{"claude", env_value("NUBOLS_WSL_CLAUDE")}}) {
            if (!saved.contains(key) || !saved[key].is_object())
                saved[key] = json::object();
            if (value.empty())
                saved[key].erase(distro);
            else
                saved[key][distro] = value;
        }
    }
    if (saved != before)
        nebula::json_io::atomic_write_json(file, saved);
}

std::string place(const std::string& folder) {
    const Setup now = setup();
    if (now.program.empty() || now.mode == "windows")
        return "";
    if (const auto inside = parse_folder(folder))
        return inside->distro;
    return now.mode == "wsl" ? now.distro : "";
}

bool out_of_reach(const std::string& folder) {
    return parse_folder(folder) && !place(folder).empty();
}

// ── Programs ─────────────────────────────────────────────────────────────────

namespace {
std::string first_line(std::string output) {
    output = output.substr(0, output.find('\n'));
    while (!output.empty() && output.back() == '\r')
        output.pop_back();
    return output;
}
std::string run(std::vector<std::string> argv, const std::string& cwd) {
    nebula::platform::SubprocessOptions options;
    options.argv = std::move(argv);
    options.cwd = cwd;
    options.stderr_null = true;
    const auto result = nebula::platform::run_command_capture(options, "", 20000);
    return result.exit_code == 0 ? result.stdout_data : "";
}
// What the other side calls a program, empty without it. Asking takes a tenth of
// a second or more, and every message tries a server that is not installed.
std::string look_up(const std::string& program, const std::vector<std::string>& asking, const std::string& cwd) {
    static std::mutex mutex;
    static std::map<std::string, std::pair<std::string, std::chrono::steady_clock::time_point>> known;
    const auto now = std::chrono::steady_clock::now();
    {
        std::lock_guard<std::mutex> lock(mutex);
        const auto last = known.find(program);
        if (last != known.end() && now - last->second.second < std::chrono::minutes(1))
            return last->second.first;
    }
    const std::string found = first_line(run(asking, cwd));
    std::lock_guard<std::mutex> lock(mutex);
    known[program] = {found, now};
    return found;
}
} // namespace

// The names of these variables, for Windows and WSL to pass them to each other.
void share(std::map<std::string, std::string>& env) {
    std::string names = env_value("WSLENV");
    for (const auto& [name, value] : env)
        names += (names.empty() ? "" : ":") + name;
    if (!env.empty())
        env["WSLENV"] = names;
}

std::string Setup::claude_in(const std::string& distro) const {
    const auto saved = claude.find(distro);
    return saved != claude.end() ? saved->second : env_value("NUBOLS_WSL_CLAUDE");
}

bool windows_program(const std::string& executable) {
    const std::string name = lowered(executable);
    return joined() && name.size() > 4 && name.compare(name.size() - 4, 4, ".exe") == 0;
}

std::string windows_claude() {
    const std::string home = own_path(env_value("NUBOLS_WINDOWS_HOME"));
    // Read here each time: the mode can change while this side runs.
    if (!joined() || home.empty() || text(nebula::json_io::load_object((nebula_root() / "wsl.json").string()), "mode") == "wsl")
        return "";
    std::error_code ignored;
    for (const auto& path : {own_path(env_value("NUBOLS_WINDOWS_CLAUDE")), home + "/.local/bin/claude.exe"})
        if (windows_program(path) && std::filesystem::is_regular_file(path, ignored))
            return path;
    const auto found =
        own_path(look_up("claude.exe", {"/mnt/c/Windows/System32/cmd.exe", "/d", "/c", "where", "claude.exe"}, "/mnt/c"));
    return windows_program(found) ? found : "";
}

std::optional<Found> look_in_wsl() {
    const Setup now = setup();
    const auto known = distributions();
    Found found{!now.distro.empty() ? now.distro : known.empty() ? "" : known.front(), "", "", ""};
    if (now.program.empty() || now.mode == "windows" || found.distro.empty())
        return std::nullopt;
    nebula::platform::SubprocessOptions options;
    options.argv = {"wsl.exe", "--distribution", found.distro};
    if (const auto user = now.users.find(found.distro); user != now.users.end())
        options.argv.insert(options.argv.end(), {"--user", user->second});
    // As the runtime there looks: what the user set, PATH, then ~/.local/bin.
    options.argv.insert(options.argv.end(),
                        {"--cd", "~", "--exec", "sh", "-c",
                         "look() { if test -n \"$2\"; then test -f \"$2\" && echo \"$1=$2\"; return; fi\n"
                         "p=$(command -v -- \"$1\") || p=$HOME/.local/bin/$1; test -f \"$p\" && echo \"$1=$p\"; }\n"
                         "look claude \"$1\"; look agy \"$2\"; echo done=",
                         "nubols", now.claude_in(found.distro), env_value("NUBOLS_WSL_ANTIGRAVITY")});
    options.env["WSL_UTF8"] = "1";
    options.stderr_null = true;
    const auto result = nebula::platform::run_command_capture(options, "", 20000);
    std::istringstream lines(result.stdout_data);
    bool answered = false;
    for (std::string line; std::getline(lines, line);) {
        line = first_line(line);
        if (line.rfind("claude=", 0) == 0)
            found.claude = line.substr(7);
        else if (line.rfind("agy=", 0) == 0)
            found.antigravity = line.substr(4);
        answered = answered || line == "done=";
    }
    if (!answered)
        found.error = "WSL did not answer";
    return found;
}

Launch launch(std::vector<std::string> argv, const std::string& cwd, std::map<std::string, std::string> env) {
    if (argv.empty())
        return {{}, {}, "no command"};
    const std::string program = argv.front();
    const std::string missing = "\"" + program + "\" is not installed";
    // A PATH of its own, or a program of the project: as it is.
    std::error_code ignored;
    if (env.count("PATH") || (program.find_first_of("/\\") != std::string::npos && !cwd.empty() &&
                              std::filesystem::exists(std::filesystem::path(cwd) / program, ignored)))
        return {std::move(argv), std::move(env), ""};
    if (const auto found = nebula::platform::find_command(program, joined()); !found.empty()) {
        argv.front() = found;
        return {std::move(argv), std::move(env), ""};
    }
    if (joined()) {
        // Windows' own programs, which WSL can start.
        const std::string shell = "/mnt/c/Windows/System32/cmd.exe";
        std::vector<std::string> named = {shell, "/d", "/c", "where"};
        if (program.find('.') != std::string::npos)
            named.push_back(program);
        named.insert(named.end(), {program + ".exe", program + ".cmd"});
        const std::string found = program.find_first_of("/\\\"&|<>^%") == std::string::npos ? look_up(program, named, "/mnt/c") : "";
        if (found.empty())
            return {{}, {}, missing + " in " + env_value("NUBOLS_WSL_SIDE") + " (WSL) or on Windows"};
        share(env);
        if (lowered(found).size() > 4 && lowered(found).substr(found.size() - 4) == ".exe") {
            argv.front() = own_path(found);
        } else {
            argv.front() = found;
            argv.insert(argv.begin(), {shell, "/d", "/c"});
        }
        return {std::move(argv), std::move(env), ""};
    }
    const Setup now = setup();
    const auto known = distributions();
    const std::string distro = !now.distro.empty() ? now.distro : known.empty() ? "" : known.front();
    if (now.program.empty() || distro.empty())
        return {std::move(argv), std::move(env), ""}; // no other side
    std::vector<std::string> through = {"wsl.exe", "--distribution", distro};
    if (const auto user = now.users.find(distro); user != now.users.end())
        through.insert(through.end(), {"--user", user->second});
    const std::string folder = linux_path(cwd, distro);
    through.insert(through.end(), {"--cd", folder.empty() || folder.front() != '/' ? "~" : folder, "--exec"});
    auto asking = through;
    asking.insert(asking.end(), {"sh", "-c", "command -v -- \"$1\"", "nubols", program});
    if (look_up(distro + "/" + program, asking, "").empty())
        return {{}, {}, missing + " on Windows or in " + distro + " (WSL)"};
    through.insert(through.end(), argv.begin(), argv.end());
    share(env);
    return {std::move(through), std::move(env), ""};
}

} // namespace nebula::runtime::wsl
