#include "runtime/execution/hook_sources.hpp"
#include "runtime/configuration/capabilities.hpp"
#include "runtime/execution/task_supervisor.hpp"
#include "runtime/paths.hpp"
#include "runtime/wsl_side.hpp"
#include "session/session_manager.hpp"
#include "util/crypto.hpp"
#include <filesystem>
#include <map>
#include <set>

void run_cron_source(const std::shared_ptr<nebula::runtime::HookSourceState>&);
void run_inotify_source(const std::shared_ptr<nebula::runtime::HookSourceState>&);
namespace nebula::runtime {
HooksConfig active_hooks() {
    HooksConfig result;
    std::set<std::string> directories{workspace_root().string()}, seen;
    auto& sessions = SessionManager::instance();
    for (const auto& name : sessions.list())
        if (const auto session = sessions.get(name))
            directories.insert(session->cwd);
    for (const auto& directory : directories) {
        auto config = load_hooks(directory);
        for (auto& hook : config.hooks) {
            // In WSL only those of projects there: the runtime on Windows, with
            // the same .nubols folder, sees to the others.
            if (wsl::joined() && std::filesystem::path(hook.source_file).parent_path() == nebula_root())
                continue;
            // The same Telegram definition can resolve a different bot token.
            const auto identity = hook.source_id + (hook.event == "telegram" ? config.telegram_token : "");
            if (!seen.insert(identity).second)
                continue;
            // Adapters execute relative file watches in the session cwd.
            if (hook.event == "file" && std::filesystem::path(hook.watch_path).is_relative())
                hook.watch_path = (std::filesystem::path(hook.cwd) / hook.watch_path).lexically_normal().string();
            if (hook.event == "telegram")
                hook.secret = config.telegram_token;
            result.hooks.push_back(std::move(hook));
        }
    }
    return result;
}
namespace {
std::map<std::string, std::shared_ptr<HookSourceState>> sources;
std::string token_key(const std::string& token) {
    unsigned char hash[nebula::util::kSha256DigestLength];
    nebula::util::sha256(token.data(), token.size(), hash);
    return std::string(reinterpret_cast<char*>(hash), sizeof(hash));
}
} // namespace
// Called only by the existing hook worker; no additional watcher thread.
void reconcile_hook_sources() {
    std::map<std::string, HooksConfig> desired;
    for (auto hook : active_hooks().hooks) {
        if (hook.event == "webhook")
            continue;
        if (hook.event == "telegram" && hook.secret.empty())
            continue;
        const auto key = hook.event == "telegram" ? "telegram:" + token_key(hook.secret) : hook.event;
        auto& config = desired[key];
        if (hook.event == "telegram") {
            config.telegram_token = hook.secret;
            hook.secret.clear();
        }
        config.hooks.push_back(std::move(hook));
    }
    for (auto it = sources.begin(); it != sources.end();) {
        if (!desired.count(it->first))
            it->second->stopped = true;
        if (it->second->done)
            it = sources.erase(it);
        else
            ++it;
    }
    for (auto& [key, config] : desired) {
        auto found = sources.find(key);
        if (found != sources.end()) {
            if (!found->second->stopped) {
                std::lock_guard<std::mutex> lock(found->second->mutex);
                found->second->config = std::move(config);
            }
            continue; // wait for a retired reader before replacing it
        }
        auto state = std::make_shared<HookSourceState>();
        state->config = std::move(config);
        sources[key] = state;
        const auto event = state->config.hooks.front().event;
        if (!TaskSupervisor::instance().start("hook-source:" + event, [state, event] {
                try {
                    if (event == "cron")
                        run_cron_source(state);
                    else if (event == "file")
                        run_inotify_source(state);
                    else
                        run_telegram_source(state);
                } catch (...) {
                    state->done = true;
                    throw;
                }
                state->done = true;
            }))
            state->done = true;
    }
    TaskSupervisor::instance().reap_completed();
}
void stop_hook_sources() {
    for (auto& [key, state] : sources)
        state->stopped = true;
    sources.clear();
}
} // namespace nebula::runtime
