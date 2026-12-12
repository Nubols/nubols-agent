#include "http/http_server.hpp"
#include "http/response.hpp"
#include "http/route_groups.hpp"
#include "runtime/pasted_images.hpp"
#include "session/session_manager.hpp"

#include <dirent.h>

namespace fs = std::filesystem;
using nebula::http::set_cors;

static std::mutex attachment_mutex;
// Walk directory descriptors rather than following symlinks or trusting a client path.
static int attachment_folder(const std::string& cwd, fs::path& folder, bool create) {
    const auto root = fs::absolute(nebula_workspace_root()).lexically_normal();
    const auto project = (cwd.empty() ? root : (root / fs::path(cwd))).lexically_normal();
    const auto relative = project.lexically_relative(root);
    if (relative.empty() || relative.is_absolute())
        return -1;
    for (const auto& part : relative)
        if (part == "..")
            return -1;
    int dir = open(root.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW);
    for (const auto& part : relative) {
        if (dir < 0)
            return -1;
        if (part == "." || part.empty())
            continue;
        int next = openat(dir, part.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW);
        close(dir);
        dir = next;
    }
    if (dir < 0)
        return -1;
    if (create)
        mkdirat(dir, "attachments", 0700);
    int next = openat(dir, "attachments", O_RDONLY | O_DIRECTORY | O_NOFOLLOW);
    close(dir);
    folder = project / "attachments";
    return next;
}

static bool valid_workspace_text(const std::string& text);

static bool workspace_relative_path(const std::string& input, fs::path& relative) {
    if (input.empty() || input == ".") {
        relative.clear();
        return true;
    }
    if (input.front() == '/' || input.find('\\') != std::string::npos || input.find('\0') != std::string::npos ||
        !valid_workspace_text(input))
        return false;
    const fs::path requested(input);
    if (requested.is_absolute())
        return false;
    relative.clear();
    for (const auto& part : requested) {
        if (part == "..")
            return false;
        if (part == "." || part.empty())
            continue;
        relative /= part;
    }
    return true;
}

static int open_workspace_directory(const fs::path& relative) {
    const fs::path root = fs::absolute(nebula_workspace_root()).lexically_normal();
    int directory = open(root.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    for (const auto& part : relative) {
        if (directory < 0)
            return -1;
        const int next = openat(directory, part.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
        close(directory);
        directory = next;
    }
    return directory;
}

static bool valid_workspace_text(const std::string& text) {
    for (std::size_t i = 0; i < text.size();) {
        const unsigned char lead = static_cast<unsigned char>(text[i]);
        std::size_t count = 0;
        unsigned int codepoint = 0;
        if (lead <= 0x7f) {
            count = 1;
            codepoint = lead;
        } else if (lead >= 0xc2 && lead <= 0xdf) {
            count = 2;
            codepoint = lead & 0x1f;
        } else if (lead >= 0xe0 && lead <= 0xef) {
            count = 3;
            codepoint = lead & 0x0f;
        } else if (lead >= 0xf0 && lead <= 0xf4) {
            count = 4;
            codepoint = lead & 0x07;
        } else
            return false;
        if (i + count > text.size())
            return false;
        for (std::size_t j = 1; j < count; ++j) {
            const unsigned char next = static_cast<unsigned char>(text[i + j]);
            if ((next & 0xc0) != 0x80)
                return false;
            codepoint = (codepoint << 6) | (next & 0x3f);
        }
        if ((count == 2 && codepoint < 0x80) || (count == 3 && codepoint < 0x800) || (count == 4 && codepoint < 0x10000) ||
            codepoint > 0x10ffff || (codepoint >= 0xd800 && codepoint <= 0xdfff))
            return false;
        i += count;
    }
    return true;
}

void nebula::http::setup_workspace_routes(httplib::Server& svr) {
    svr.Post("/files/upload", [](const httplib::Request& req, httplib::Response& res) {
        set_cors(res);
        std::lock_guard<std::mutex> lock(attachment_mutex);
        auto fail = [&](int status, const char* message) {
            res.status = status;
            res.set_content(json{{"error", message}}.dump(), "application/json");
        };
        const auto name = req.get_param_value("name");
        if (name.empty() || name.size() > 180 || name == "." || name == ".." || name.find_first_of("/\\") != std::string::npos ||
            std::any_of(name.begin(), name.end(), [](unsigned char c) {
                return c < 32 || c == 127;
            })) {
            fail(400, "Invalid filename");
            return;
        }
        if (req.body.empty() || req.body.size() > 10 * 1024 * 1024) {
            fail(413, "Files must be between 1 byte and 10 MiB");
            return;
        }
        fs::path folder;
        int dir = attachment_folder(req.get_param_value("cwd"), folder, true);
        if (dir < 0) {
            fail(409, "Unsafe attachment directory");
            return;
        }
        size_t used = 0;
        DIR* listing = fdopendir(dup(dir));
        if (!listing) {
            close(dir);
            fail(500, "Cannot inspect attachment storage");
            return;
        }
        while (auto* entry = readdir(listing)) {
            struct stat st {};
            if (fstatat(dir, entry->d_name, &st, AT_SYMLINK_NOFOLLOW) == 0 && S_ISREG(st.st_mode))
                used += st.st_size;
        }
        closedir(listing);
        if (used + req.body.size() > 25 * 1024 * 1024) {
            close(dir);
            fail(413, "Attachment folder storage limit is 25 MiB; remove old attachments first");
            return;
        }
        const auto stored = std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()) + "-" + name;
        int file = openat(dir, stored.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW, 0600);
        if (file < 0) {
            close(dir);
            fail(500, "Cannot create attachment");
            return;
        }
        size_t written = 0;
        while (written < req.body.size()) {
            auto n = write(file, req.body.data() + written, req.body.size() - written);
            if (n <= 0)
                break;
            written += n;
        }
        const bool ok = written == req.body.size() && fsync(file) == 0;
        close(file);
        if (!ok)
            unlinkat(dir, stored.c_str(), 0);
        close(dir);
        if (!ok) {
            fail(507, "Cannot store attachment");
            return;
        }
        res.set_content(json{{"path", (folder / stored).string()}, {"size", written}}.dump(), "application/json");
    });
    // A pasted image stays in the private state folder, not in the project.
    svr.Post("/files/pasted-image", [](const httplib::Request& req, httplib::Response& res) {
        set_cors(res);
        const auto path = nebula::runtime::store_pasted_image(req.body);
        if (path.empty()) {
            res.status = req.body.size() > nebula::runtime::kMaximumInputImage ? 413 : 400;
            res.set_content(R"({"error":"Expected a PNG image of at most 10 MiB"})", "application/json");
            return;
        }
        res.status = 201;
        res.set_content(json{{"path", path}, {"size", req.body.size()}}.dump(), "application/json");
    });
    svr.Delete("/files/pasted-image", [](const httplib::Request& req, httplib::Response& res) {
        set_cors(res);
        res.status = nebula::runtime::remove_pasted_image(req.get_param_value("path")) ? 204 : 404;
    });
    svr.Delete("/files/attachment", [](const httplib::Request& req, httplib::Response& res) {
        set_cors(res);
        std::lock_guard<std::mutex> lock(attachment_mutex);
        const fs::path path(req.get_param_value("path"));
        const auto name = path.filename().string();
        const auto dash = name.find('-');
        if (!path.is_absolute() || path != path.lexically_normal() || path.parent_path().filename() != "attachments" ||
            dash == std::string::npos || dash == 0 || !std::all_of(name.begin(), name.begin() + dash, [](unsigned char c) {
                return std::isdigit(c);
            })) {
            res.status = 400;
            res.set_content("Invalid attachment path", "text/plain");
            return;
        }
        fs::path folder;
        int dir = attachment_folder(path.parent_path().parent_path().string(), folder, false);
        if (dir < 0) {
            res.status = 409;
            res.set_content("Unsafe attachment directory", "text/plain");
            return;
        }
        struct stat st {};
        const int found = fstatat(dir, name.c_str(), &st, AT_SYMLINK_NOFOLLOW);
        if (found != 0 || !S_ISREG(st.st_mode)) {
            close(dir);
            res.status = 404;
            res.set_content("Attachment not found", "text/plain");
            return;
        }
        const int removed = unlinkat(dir, name.c_str(), 0);
        close(dir);
        res.status = removed == 0 ? 204 : 500;
    });

    svr.Get("/workspace/files", [](const httplib::Request& req, httplib::Response& res) {
        set_cors(res);
        fs::path relative;
        if (!workspace_relative_path(req.get_param_value("path"), relative)) {
            res.status = 400;
            res.set_content(json{{"error", "Invalid workspace path"}}.dump(), "application/json");
            return;
        }
        const int directory = open_workspace_directory(relative);
        if (directory < 0) {
            res.status = 404;
            res.set_content(json{{"error", "Workspace directory not found"}}.dump(), "application/json");
            return;
        }
        DIR* listing = fdopendir(dup(directory));
        if (!listing) {
            close(directory);
            res.status = 500;
            res.set_content(json{{"error", "Cannot inspect workspace directory"}}.dump(), "application/json");
            return;
        }
        json entries = json::array();
        bool truncated = false;
        while (auto* entry = readdir(listing)) {
            const std::string name = entry->d_name;
            if (name == "." || name == ".." || !valid_workspace_text(name))
                continue;
            struct stat info {};
            if (fstatat(directory, name.c_str(), &info, AT_SYMLINK_NOFOLLOW) != 0)
                continue;
            const bool is_directory = S_ISDIR(info.st_mode);
            if (!is_directory && !S_ISREG(info.st_mode))
                continue;
            if (entries.size() >= 2000) {
                truncated = true;
                break;
            }
            const fs::path child = relative / name;
            entries.push_back({{"name", name},
                               {"path", child.empty() ? "." : child.generic_string()},
                               {"type", is_directory ? "directory" : "file"},
                               {"size", is_directory ? 0 : static_cast<std::uint64_t>(std::max<off_t>(0, info.st_size))}});
        }
        closedir(listing);
        close(directory);
        std::sort(entries.begin(), entries.end(), [](const json& a, const json& b) {
            const bool a_directory = a.value("type", "") == "directory";
            const bool b_directory = b.value("type", "") == "directory";
            if (a_directory != b_directory)
                return a_directory;
            return a.value("name", "") < b.value("name", "");
        });
        res.set_content(json{{"path", relative.empty() ? "." : relative.generic_string()},
                             {"entries", std::move(entries)},
                             {"truncated", truncated}}
                            .dump(),
                        "application/json");
    });

    svr.Get("/workspace/file", [](const httplib::Request& req, httplib::Response& res) {
        set_cors(res);
        fs::path relative;
        const std::string requested = req.get_param_value("path");
        if (requested.empty() || !workspace_relative_path(requested, relative) || relative.empty()) {
            res.status = 400;
            res.set_content(json{{"error", "Invalid workspace file path"}}.dump(), "application/json");
            return;
        }
        const std::string filename = relative.filename().string();
        const fs::path parent = relative.parent_path();
        const int directory = open_workspace_directory(parent);
        if (directory < 0) {
            res.status = 404;
            res.set_content(json{{"error", "Workspace file not found"}}.dump(), "application/json");
            return;
        }
        const int file = openat(directory, filename.c_str(), O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
        close(directory);
        if (file < 0) {
            res.status = 404;
            res.set_content(json{{"error", "Workspace file not found"}}.dump(), "application/json");
            return;
        }
        struct stat info {};
        if (fstat(file, &info) != 0 || !S_ISREG(info.st_mode)) {
            close(file);
            res.status = 400;
            res.set_content(json{{"error", "Path is not a regular file"}}.dump(), "application/json");
            return;
        }
        constexpr std::size_t max_preview_bytes = 2 * 1024 * 1024;
        const std::size_t size = static_cast<std::size_t>(std::max<off_t>(0, info.st_size));
        if (size > max_preview_bytes) {
            close(file);
            res.status = 413;
            res.set_content(json{{"error", "File is larger than the 2 MiB preview limit"}, {"too_large", true}, {"size", size}}.dump(),
                            "application/json");
            return;
        }
        std::string content(size, '\0');
        std::size_t read_bytes = 0;
        while (read_bytes < size) {
            const ssize_t count = read(file, content.data() + read_bytes, size - read_bytes);
            if (count <= 0)
                break;
            read_bytes += static_cast<std::size_t>(count);
        }
        close(file);
        if (read_bytes != size) {
            res.status = 500;
            res.set_content(json{{"error", "Cannot read workspace file"}}.dump(), "application/json");
            return;
        }
        const bool binary = content.find('\0') != std::string::npos || !valid_workspace_text(content);
        res.set_content(
            json{{"path", relative.generic_string()}, {"content", binary ? "" : content}, {"size", size}, {"binary", binary}}.dump(),
            "application/json");
    });

    svr.Put("/workspace/file", [](const httplib::Request& req, httplib::Response& res) {
        set_cors(res);
        const json body = json::parse(req.body, nullptr, false);
        fs::path relative;
        if (!body.is_object() || !body.contains("path") || !body["path"].is_string() || !body.contains("content") ||
            !body["content"].is_string() || !body.contains("expected_content") || !body["expected_content"].is_string() ||
            !workspace_relative_path(body["path"].get<std::string>(), relative) || relative.empty()) {
            res.status = 400;
            res.set_content(json{{"error", "path, content and expected_content are required"}}.dump(), "application/json");
            return;
        }
        const std::string content = body["content"].get<std::string>();
        const std::string expected = body["expected_content"].get<std::string>();
        constexpr std::size_t limit = 2 * 1024 * 1024;
        if (content.size() > limit || expected.size() > limit) {
            res.status = 413;
            res.set_content(R"({"error":"File exceeds the 2 MiB editing limit"})", "application/json");
            return;
        }
        if (!valid_workspace_text(content) || content.find('\0') != std::string::npos || !valid_workspace_text(expected) ||
            expected.find('\0') != std::string::npos) {
            res.status = 400;
            res.set_content(R"({"error":"Only UTF-8 text files can be edited"})", "application/json");
            return;
        }
        const int directory = open_workspace_directory(relative.parent_path());
        const std::string name = relative.filename().string();
        const int file = directory < 0 ? -1 : openat(directory, name.c_str(), O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
        struct stat info {};
        if (file < 0 || fstat(file, &info) != 0 || !S_ISREG(info.st_mode)) {
            if (file >= 0)
                close(file);
            if (directory >= 0)
                close(directory);
            res.status = 404;
            res.set_content(R"({"error":"Workspace file not found"})", "application/json");
            return;
        }
        if (info.st_size < 0 || static_cast<std::uint64_t>(info.st_size) > limit) {
            close(file);
            close(directory);
            res.status = 413;
            res.set_content(R"({"error":"File exceeds the 2 MiB editing limit"})", "application/json");
            return;
        }
        std::string current(static_cast<std::size_t>(info.st_size), '\0');
        std::size_t offset = 0;
        while (offset < current.size()) {
            const ssize_t count = read(file, current.data() + offset, current.size() - offset);
            if (count <= 0)
                break;
            offset += static_cast<std::size_t>(count);
        }
        close(file);
        if (offset != current.size()) {
            close(directory);
            res.status = 500;
            res.set_content(R"({"error":"Cannot read workspace file"})", "application/json");
            return;
        }
        if (current != expected) {
            close(directory);
            res.status = 409;
            res.set_content(R"({"error":"File changed on disk; reload before saving"})", "application/json");
            return;
        }
        static std::atomic<unsigned long> write_sequence{0};
        const std::string temporary = ".nubols-write-" + std::to_string(getpid()) + "-" + std::to_string(++write_sequence);
        const int output = openat(directory, temporary.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600);
        if (output < 0) {
            close(directory);
            res.status = 500;
            res.set_content(R"({"error":"Cannot create temporary workspace file"})", "application/json");
            return;
        }
        offset = 0;
        while (offset < content.size()) {
            const ssize_t count = write(output, content.data() + offset, content.size() - offset);
            if (count <= 0)
                break;
            offset += static_cast<std::size_t>(count);
        }
        const bool written = offset == content.size() && fchmod(output, info.st_mode & 0777) == 0 && fsync(output) == 0;
        close(output);
        struct stat latest {};
        const bool unchanged = fstatat(directory, name.c_str(), &latest, AT_SYMLINK_NOFOLLOW) == 0 && S_ISREG(latest.st_mode) &&
                               latest.st_dev == info.st_dev && latest.st_ino == info.st_ino && latest.st_size == info.st_size &&
                               latest.st_mtim.tv_sec == info.st_mtim.tv_sec && latest.st_mtim.tv_nsec == info.st_mtim.tv_nsec &&
                               latest.st_ctim.tv_sec == info.st_ctim.tv_sec && latest.st_ctim.tv_nsec == info.st_ctim.tv_nsec;
        const bool saved = written && unchanged && renameat(directory, temporary.c_str(), directory, name.c_str()) == 0;
        if (!saved)
            unlinkat(directory, temporary.c_str(), 0);
        close(directory);
        if (!saved) {
            res.status = unchanged ? 500 : 409;
            res.set_content(unchanged ? R"({"error":"Cannot save workspace file"})"
                                      : R"({"error":"File changed on disk; reload before saving"})",
                            "application/json");
            return;
        }
        res.set_content(
            json{{"path", relative.generic_string()}, {"content", content}, {"size", content.size()}, {"binary", false}}.dump(),
            "application/json");
    });
}
