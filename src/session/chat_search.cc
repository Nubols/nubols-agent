#include "session/chat_search.hpp"
#include "session/chat_title.hpp"
#include "session/session.hpp"
#include <algorithm>
#include <cctype>
#include <chrono>
#include <filesystem>
#include <map>
#include <mutex>
#include <set>
#include <sstream>

namespace {
namespace fs = std::filesystem;
struct Document {
    fs::file_time_type transcript_time;
    uintmax_t size = 0;
    json entry;
    std::string title, project, text;
    std::vector<std::string> messages;
};
std::string lower(std::string text) {
    for (char& c : text)
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return text;
}
std::string readable(const std::string& text) {
    std::string out;
    bool space = false;
    for (unsigned char c : text) {
        if (std::isspace(c)) {
            space = !out.empty();
            continue;
        }
        if (space)
            out += ' ';
        space = false;
        out += static_cast<char>(c);
    }
    return out;
}
std::string message_text(const json& message) {
    const std::string role = message.value("role", "");
    if (role != "user" && role != "assistant")
        return "";
    const auto content = message.find("content");
    if (content == message.end())
        return "";
    if (content->is_string())
        return readable(content->get<std::string>());
    std::string text;
    if (content->is_array())
        for (const auto& part : *content) {
            if (part.is_object() && part.value("type", "text") == "text" && part.contains("text") && part["text"].is_string())
                text += part["text"].get<std::string>() + " ";
        }
    return readable(text);
}
bool contains_all(const std::string& text, const std::vector<std::string>& terms) {
    return std::all_of(terms.begin(), terms.end(), [&](const auto& term) {
        return text.find(term) != std::string::npos;
    });
}
std::string snippet(const Document& doc, const std::vector<std::string>& terms) {
    std::string text = doc.messages.empty() ? "" : doc.messages.back();
    size_t match = 0;
    for (const auto& message : doc.messages) {
        const std::string normalized = lower(message);
        for (const auto& term : terms) {
            const auto pos = normalized.find(term);
            if (pos != std::string::npos) {
                text = message;
                match = pos;
                goto found;
            }
        }
    }
found:
    size_t start = match > 65 ? match - 65 : 0;
    while (start > 0 && (static_cast<unsigned char>(text[start]) & 0xc0) == 0x80)
        --start;
    size_t end = std::min(text.size(), start + 200);
    while (end < text.size() && (static_cast<unsigned char>(text[end]) & 0xc0) == 0x80)
        ++end;
    return (start ? "…" : "") + text.substr(start, end - start) + (end < text.size() ? "…" : "");
}
} // namespace

json search_chats(const std::string& query, int limit, int offset) {
    // Cache is scoped to the configured runtime home; no cross-workspace data.
    static std::mutex mutex;
    static std::string root;
    static std::map<std::string, Document> index;
    std::lock_guard<std::mutex> lock(mutex);
    if (root != nebula_dir()) {
        index.clear();
        root = nebula_dir();
    }
    const auto names = list_chats();
    const std::set<std::string> present(names.begin(), names.end());
    for (auto it = index.begin(); it != index.end();) {
        if (!present.count(it->first))
            it = index.erase(it);
        else
            ++it;
    }
    const auto workspace = nebula_workspace_root();
    std::map<std::pair<std::string, std::string>, std::string> resolved_cwds;
    auto resolve_cached_cwd = [&](const SessionSummary& s) -> const std::string& {
        auto [it, added] = resolved_cwds.try_emplace({s.raw_cwd, s.workspace_root});
        if (added)
            it->second = resolve_session_cwd_string(s.raw_cwd, s.workspace_root);
        return it->second;
    };
    for (const auto& name : names) {
        if (is_transient_chat(name))
            continue;
        std::error_code ec;
        fs::path file = fs::path(root) / "chats" / (name + ".json");
        const auto time = fs::last_write_time(file, ec);
        if (ec) {
            index.erase(name);
            continue;
        }
        const auto size = fs::file_size(file, ec);
        if (ec)
            continue;
        auto existing = index.find(name);
        // Parent workspace metadata can change independently: refresh metadata
        // every query, while decoding the large transcript only when changed.
        const SessionSummary summary = load_session_summary(name);
        const SessionMeta& meta = summary.meta;
        Document& doc = index[name];
        if (existing == index.end() || doc.transcript_time != time || doc.size != size) {
            doc.messages.clear();
            doc.text.clear();
            for (const auto& message : load_chat(name)) {
                if (!message.is_object())
                    continue;
                std::string text = message_text(message);
                if (text.empty())
                    continue;
                doc.text += lower(text) + "\n";
                doc.messages.push_back(std::move(text));
            }
            doc.transcript_time = time;
            doc.size = size;
        }
        const auto& cwd = meta.parent_chat.empty() ? resolve_cached_cwd(summary)
                                                   : resolve_cached_cwd(load_session_summary(meta.parent_chat));
        std::string project = cwd == workspace ? "Workspace" : fs::path(cwd).filename().string();
        if (project.empty())
            project = "Workspace";
        const std::string title = display_chat_title(meta.display_name.empty() ? name : meta.display_name);
        const auto system_time = std::chrono::time_point_cast<std::chrono::milliseconds>(time - fs::file_time_type::clock::now() +
                                                                                         std::chrono::system_clock::now());
        doc.entry = {{"name", name},
                     {"display_name", title},
                     {"project", project},
                     {"cwd", cwd},
                     {"workspace_root", workspace},
                     {"agent", summary.agent},
                     {"kind", meta.kind},
                     {"parent_chat", meta.parent_chat},
                     {"terminal", meta.terminal},
                     {"updated_at_ms", system_time.time_since_epoch().count()}};
        doc.title = lower(title + " " + name);
        doc.project = lower(project + " " + cwd);
    }
    std::vector<std::string> terms;
    std::istringstream words(lower(query));
    for (std::string word; words >> word;)
        terms.push_back(word);
    struct Match {
        int rank;
        const Document* doc;
    };
    std::vector<Match> matches;
    for (const auto& [_, doc] : index) {
        if (!contains_all(doc.title + " " + doc.project + " " + doc.text, terms))
            continue;
        const int rank = contains_all(doc.title, terms) ? 0 : contains_all(doc.project, terms) ? 1 : 2;
        matches.push_back({rank, &doc});
    }
    std::sort(matches.begin(), matches.end(), [](const auto& a, const auto& b) {
        if (a.rank != b.rank)
            return a.rank < b.rank;
        const auto at = a.doc->transcript_time, bt = b.doc->transcript_time;
        if (at != bt)
            return at > bt;
        return a.doc->entry["name"].template get<std::string>() < b.doc->entry["name"].template get<std::string>();
    });
    // Rank matching families, then keep their parent and every child together.
    // Only the initial hit must match; related rows provide navigation context.
    std::map<std::string, std::vector<const Document*>> children;
    for (const auto& [_, doc] : index) {
        const auto parent = doc.entry.value("parent_chat", "");
        if (!parent.empty())
            children[parent].push_back(&doc);
    }
    std::vector<Match> families;
    std::set<std::string> emitted;
    auto append = [&](const Document* doc) {
        if (emitted.insert(doc->entry.value("name", "")).second)
            families.push_back({0, doc});
    };
    for (const auto& match : matches) {
        const auto parent = match.doc->entry.value("parent_chat", "");
        const auto family = parent.empty() ? match.doc->entry.value("name", "") : parent;
        const auto root = index.find(family);
        if (root != index.end())
            append(&root->second);
        for (const auto* child : children[family])
            append(child);
        append(match.doc);
    }
    matches = std::move(families);
    limit = std::clamp(limit, 1, 100);
    offset = std::max(0, offset);
    json results = json::array();
    for (size_t i = static_cast<size_t>(offset); i < matches.size() && results.size() < static_cast<size_t>(limit); ++i) {
        json result = matches[i].doc->entry;
        result["snippet"] = snippet(*matches[i].doc, terms);
        results.push_back(std::move(result));
    }
    return {{"chats", results}, {"total", matches.size()}, {"total_chats", index.size()}, {"limit", limit}, {"offset", offset}};
}
