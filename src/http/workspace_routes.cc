#include "http/http_server.hpp"
#include "http/response.hpp"
#include "http/route_groups.hpp"
#include "platform/fs.hpp"
#include "platform/process.hpp"
#include "runtime/pasted_images.hpp"
#include "runtime/wsl_side.hpp"
#include "session/session_manager.hpp"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <map>
#include <memory>
#include <mutex>

namespace fs = std::filesystem;
using nebula::http::set_cors;

static std::mutex attachment_mutex;

// Walk each path component without following symlinks so a client path cannot escape the workspace.
static bool resolve_no_symlink_dir(const fs::path& root, const fs::path& relative, fs::path& resolved) {
    std::error_code ec;
    auto st = fs::symlink_status(root, ec);
    if (ec || fs::is_symlink(st) || !fs::is_directory(st))
        return false;
    fs::path current = root;
    for (const auto& part : relative) {
        if (part == "." || part.empty())
            continue;
        if (part == "..")
            return false;
        current /= part;
        st = fs::symlink_status(current, ec);
        if (ec || fs::is_symlink(st) || !fs::is_directory(st))
            return false;
    }
    resolved = std::move(current);
    return true;
}

// The home folder that holds a project. In WSL that is Windows' or its own.
static fs::path home_of(const std::string& cwd) {
    const auto below = [&](const fs::path& home) {
        const auto rest = fs::path(cwd).lexically_normal().lexically_relative(home);
        return !rest.empty() && *rest.begin() != "..";
    };
    const auto root = fs::absolute(nebula_workspace_root()).lexically_normal();
    const auto own = fs::path(nebula::platform::home_dir()).lexically_normal();
    return nebula::runtime::wsl::joined() && !below(root) && below(own) ? own : root;
}

static bool attachment_folder(const std::string& cwd, fs::path& folder, bool create) {
    const auto root = home_of(cwd);
    const auto project = (cwd.empty() ? root : (root / fs::path(cwd))).lexically_normal();
    const auto relative = project.lexically_relative(root);
    if (relative.empty() || relative.is_absolute())
        return false;
    for (const auto& part : relative)
        if (part == "..")
            return false;
    fs::path dir;
    if (!resolve_no_symlink_dir(root, relative, dir))
        return false;
    const fs::path attachments = dir / "attachments";
    std::error_code ec;
    if (create) {
        fs::create_directory(attachments, ec);
        nebula::platform::restrict_dir_permissions(attachments);
        ec.clear();
    }
    const auto st = fs::symlink_status(attachments, ec);
    if (ec || fs::is_symlink(st) || !fs::is_directory(st))
        return false;
    folder = attachments;
    return true;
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

static bool resolve_workspace_directory(const fs::path& relative, fs::path& resolved) {
    const fs::path root = fs::absolute(nebula_workspace_root()).lexically_normal();
    return resolve_no_symlink_dir(root, relative, resolved);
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

// An existing file or folder of the workspace, never through a link.
// Otherwise answers the request and returns false.
static bool resolve_workspace_entry(const std::string& path, fs::path& target, httplib::Response& res) {
    fs::path relative, directory;
    const bool valid = !path.empty() && workspace_relative_path(path, relative) && !relative.empty();
    std::error_code ec;
    if (valid && resolve_workspace_directory(relative.parent_path(), directory)) {
        target = directory / relative.filename();
        const auto st = fs::symlink_status(target, ec);
        if (!ec && !fs::is_symlink(st) && (fs::is_regular_file(st) || fs::is_directory(st)))
            return true;
    }
    res.status = valid ? 404 : 400;
    res.set_content(json{{"error", valid ? "Workspace file not found" : "Invalid workspace path"}}.dump(), "application/json");
    return false;
}

static std::string image_content_type(const fs::path& path) {
    static const std::map<std::string, std::string> types = {
        {".png", "image/png"},   {".jpg", "image/jpeg"}, {".jpeg", "image/jpeg"},  {".gif", "image/gif"},    {".webp", "image/webp"},
        {".avif", "image/avif"}, {".bmp", "image/bmp"},  {".ico", "image/x-icon"}, {".svg", "image/svg+xml"}};
    std::string extension = path.extension().string();
    std::transform(extension.begin(), extension.end(), extension.begin(), [](unsigned char c) {
        return static_cast<char>(std::tolower(c));
    });
    const auto found = types.find(extension);
    return found == types.end() ? "application/octet-stream" : found->second;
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
        if (!attachment_folder(req.get_param_value("cwd"), folder, true)) {
            fail(409, "Unsafe attachment directory");
            return;
        }
        std::size_t used = 0;
        std::error_code ec;
        fs::directory_iterator it(folder, ec);
        if (ec) {
            fail(500, "Cannot inspect attachment storage");
            return;
        }
        for (const auto& entry : it) {
            std::error_code entry_ec;
            const auto st = entry.symlink_status(entry_ec);
            if (!entry_ec && !fs::is_symlink(st) && fs::is_regular_file(st)) {
                const auto sz = fs::file_size(entry.path(), entry_ec);
                if (!entry_ec)
                    used += static_cast<std::size_t>(sz);
            }
        }
        if (used + req.body.size() > 25 * 1024 * 1024) {
            fail(413, "Attachment folder storage limit is 25 MiB; remove old attachments first");
            return;
        }
        const auto stored = std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()) + "-" + name;
        const fs::path target = folder / stored;
        if (!nebula::platform::create_new_file(target, req.body.data(), req.body.size(), 0600)) {
            fs::remove(target, ec);
            fail(507, "Cannot store attachment");
            return;
        }
        res.set_content(json{{"path", target.string()}, {"size", req.body.size()}}.dump(), "application/json");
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
        if (!attachment_folder(path.parent_path().parent_path().string(), folder, false)) {
            res.status = 409;
            res.set_content("Unsafe attachment directory", "text/plain");
            return;
        }
        const fs::path target = folder / name;
        std::error_code ec;
        const auto st = fs::symlink_status(target, ec);
        if (ec || fs::is_symlink(st) || !fs::is_regular_file(st)) {
            res.status = 404;
            res.set_content("Attachment not found", "text/plain");
            return;
        }
        const bool removed = fs::remove(target, ec) && !ec;
        res.status = removed ? 204 : 500;
    });

    svr.Get("/workspace/files", [](const httplib::Request& req, httplib::Response& res) {
        set_cors(res);
        fs::path relative;
        if (!workspace_relative_path(req.get_param_value("path"), relative)) {
            res.status = 400;
            res.set_content(json{{"error", "Invalid workspace path"}}.dump(), "application/json");
            return;
        }
        fs::path directory;
        if (!resolve_workspace_directory(relative, directory)) {
            res.status = 404;
            res.set_content(json{{"error", "Workspace directory not found"}}.dump(), "application/json");
            return;
        }
        std::error_code ec;
        fs::directory_iterator it(directory, ec);
        if (ec) {
            res.status = 500;
            res.set_content(json{{"error", "Cannot inspect workspace directory"}}.dump(), "application/json");
            return;
        }
        json entries = json::array();
        bool truncated = false;
        for (const auto& entry : it) {
            const std::string name = entry.path().filename().string();
            if (name == "." || name == ".." || !valid_workspace_text(name))
                continue;
            std::error_code entry_ec;
            const auto st = entry.symlink_status(entry_ec);
            if (entry_ec || fs::is_symlink(st))
                continue;
            const bool is_directory = fs::is_directory(st);
            if (!is_directory && !fs::is_regular_file(st))
                continue;
            if (entries.size() >= 2000) {
                truncated = true;
                break;
            }
            std::uint64_t size = 0;
            if (!is_directory) {
                const auto sz = fs::file_size(entry.path(), entry_ec);
                if (!entry_ec)
                    size = static_cast<std::uint64_t>(sz);
            }
            const fs::path child = relative / name;
            entries.push_back({{"name", name},
                               {"path", child.empty() ? "." : child.generic_string()},
                               {"type", is_directory ? "directory" : "file"},
                               {"size", size}});
        }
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
        fs::path directory;
        if (!resolve_workspace_directory(parent, directory)) {
            res.status = 404;
            res.set_content(json{{"error", "Workspace file not found"}}.dump(), "application/json");
            return;
        }
        const fs::path target = directory / filename;
        std::error_code ec;
        const auto st = fs::symlink_status(target, ec);
        // A link is reported as missing, as on save: its target is never revealed.
        if (ec || !fs::exists(st) || fs::is_symlink(st)) {
            res.status = 404;
            res.set_content(json{{"error", "Workspace file not found"}}.dump(), "application/json");
            return;
        }
        if (!fs::is_regular_file(st)) {
            res.status = 400;
            res.set_content(json{{"error", "Path is not a regular file"}}.dump(), "application/json");
            return;
        }
        constexpr std::size_t max_preview_bytes = 2 * 1024 * 1024;
        const auto raw_size = fs::file_size(target, ec);
        if (ec) {
            res.status = 500;
            res.set_content(json{{"error", "Cannot read workspace file"}}.dump(), "application/json");
            return;
        }
        const std::size_t size = static_cast<std::size_t>(raw_size);
        if (size > max_preview_bytes) {
            res.status = 413;
            res.set_content(json{{"error", "File is larger than the 2 MiB preview limit"}, {"too_large", true}, {"size", size}}.dump(),
                            "application/json");
            return;
        }
        std::string content;
        const auto read_status = nebula::platform::read_regular_file(target, max_preview_bytes, content);
        if (read_status != nebula::platform::RegularReadResult::Ok) {
            res.status = read_status == nebula::platform::RegularReadResult::Missing ? 404 : 500;
            res.set_content(json{{"error", "Cannot read workspace file"}}.dump(), "application/json");
            return;
        }
        const bool binary = content.find('\0') != std::string::npos || !valid_workspace_text(content);
        res.set_content(
            json{{"path", relative.generic_string()}, {"content", binary ? "" : content}, {"size", content.size()}, {"binary", binary}}
                .dump(),
            "application/json");
    });

    // The file's bytes, for images and downloads. Always an attachment, so a
    // browser never runs an HTML or SVG file as a page of this origin.
    svr.Get("/workspace/raw", [](const httplib::Request& req, httplib::Response& res) {
        set_cors(res);
        res.set_header("Cache-Control", "no-store");
        res.set_header("X-Content-Type-Options", "nosniff");
        res.set_header("Content-Security-Policy", "default-src 'none'; sandbox");
        fs::path target;
        if (!resolve_workspace_entry(req.get_param_value("path"), target, res))
            return;
        std::error_code ec;
        const auto size = fs::file_size(target, ec);
        auto file = std::make_shared<std::ifstream>(target, std::ios::binary);
        if (ec || !fs::is_regular_file(target, ec) || !*file) {
            res.status = 400;
            res.set_content(json{{"error", "Cannot read this file"}}.dump(), "application/json");
            return;
        }
        res.set_header("Content-Disposition", "attachment");
        const std::string type = image_content_type(target);
        if (size == 0) {
            res.set_content("", type);
            return;
        }
        res.set_content_provider(static_cast<std::size_t>(size), type,
                                 [file](std::size_t offset, std::size_t length, httplib::DataSink& sink) {
                                     char buffer[65536];
                                     file->clear();
                                     file->seekg(static_cast<std::streamoff>(offset));
                                     file->read(buffer, static_cast<std::streamsize>(std::min(length, sizeof buffer)));
                                     // Nothing read: the file got shorter meanwhile.
                                     return file->gcount() > 0 && sink.write(buffer, static_cast<std::size_t>(file->gcount()));
                                 });
    });

    svr.Post("/workspace/rename", [](const httplib::Request& req, httplib::Response& res) {
        set_cors(res);
        auto refuse = [&](int status, const char* message) {
            res.status = status;
            res.set_content(json{{"error", message}}.dump(), "application/json");
        };
        const json body = json::parse(req.body, nullptr, false);
        if (!body.is_object() || !body.contains("path") || !body["path"].is_string() || !body.contains("name") ||
            !body["name"].is_string())
            return refuse(400, "path and name are required");
        const std::string name = body["name"];
        const bool unusable = name.empty() || name == "." || name == ".." || name.size() > 255 || !valid_workspace_text(name) ||
                              std::any_of(name.begin(), name.end(), [](unsigned char c) {
                                  return c < 32 || c == 127 || c == '/' || c == '\\';
                              });
        if (unusable)
            return refuse(400, "This name cannot be used. Leave out / and \\.");
        fs::path source;
        if (!resolve_workspace_entry(body["path"], source, res))
            return;
        const fs::path target = source.parent_path() / name;
        std::error_code ec;
        const bool taken = fs::exists(fs::symlink_status(target, ec));
        // Changing only the case names the same file on macOS.
        if (taken && !fs::equivalent(source, target, ec))
            return refuse(409, "A file or folder with this name already exists.");
        ec.clear();
        fs::rename(source, target, ec);
        if (ec)
            return refuse(500, "Could not rename it. Check that you may change this folder.");
        fs::path relative;
        workspace_relative_path(body["path"], relative);
        res.set_content(json{{"path", (relative.parent_path() / name).generic_string()}}.dump(), "application/json");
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
        fs::path directory;
        if (!resolve_workspace_directory(relative.parent_path(), directory)) {
            res.status = 404;
            res.set_content(R"({"error":"Workspace file not found"})", "application/json");
            return;
        }
        const std::string name = relative.filename().string();
        const fs::path target = directory / name;
        std::error_code ec;
        const auto st = fs::symlink_status(target, ec);
        nebula::platform::FileStamp before_stamp;
        if (ec || fs::is_symlink(st) || !fs::is_regular_file(st) ||
            !nebula::platform::stat_file_stamp(target.string(), before_stamp)) {
            res.status = 404;
            res.set_content(R"({"error":"Workspace file not found"})", "application/json");
            return;
        }
        if (before_stamp.size > limit) {
            res.status = 413;
            res.set_content(R"({"error":"File exceeds the 2 MiB editing limit"})", "application/json");
            return;
        }
        std::string current;
        if (nebula::platform::read_regular_file(target, limit, current) != nebula::platform::RegularReadResult::Ok) {
            res.status = 500;
            res.set_content(R"({"error":"Cannot read workspace file"})", "application/json");
            return;
        }
        if (current != expected) {
            res.status = 409;
            res.set_content(R"({"error":"File changed on disk; reload before saving"})", "application/json");
            return;
        }
        static std::atomic<unsigned long> write_sequence{0};
        const fs::path temporary =
            directory / (".nubols-write-" + std::to_string(nebula::platform::process_id()) + "-" + std::to_string(++write_sequence));
        if (!nebula::platform::create_new_file(temporary, content.data(), content.size(), 0600)) {
            res.status = 500;
            res.set_content(R"({"error":"Cannot create temporary workspace file"})", "application/json");
            return;
        }
        fs::permissions(temporary, st.permissions(), ec);
        ec.clear();
        nebula::platform::FileStamp latest_stamp;
        const auto latest_st = fs::symlink_status(target, ec);
        const bool unchanged = !ec && !fs::is_symlink(latest_st) && fs::is_regular_file(latest_st) &&
                               nebula::platform::stat_file_stamp(target.string(), latest_stamp) && latest_stamp == before_stamp;
        bool saved = false;
        if (unchanged) {
            fs::rename(temporary, target, ec);
            saved = !ec;
        }
        if (!saved)
            fs::remove(temporary, ec);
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
