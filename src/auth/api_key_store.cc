#include "auth/api_key_store.hpp"
#include "platform/subprocess.hpp"

#include "runtime/configuration/credential_store.hpp"
#include "session/session.hpp"

#include <chrono>
#include <cstdlib>
#include <exception>
#include <map>
#include <mutex>

namespace {

std::string key_path(const std::string& id) {
    return nebula_dir() + "/oauth/" + id + ".json";
}

// NUBOLS_CREDENTIAL_HELPER names a program that keeps keys in an OS keychain,
// like Git's credential helpers: `helper get NAME` prints the key, `helper
// store NAME` reads it from stdin, `helper erase NAME` removes it. Each exits 0
// on success. Keys never appear in arguments or the environment.
std::string helper_path() {
    const char* helper = std::getenv("NUBOLS_CREDENTIAL_HELPER");
    return helper && *helper == '/' ? helper : "";
}

struct HelperResult {
    int status = -1;
    std::string output;
};

HelperResult run_helper(const std::string& action, const std::string& id, const std::string& input = "") {
    HelperResult result;
    nebula::platform::SubprocessOptions opts;
    opts.argv = {helper_path(), action, "nubols/" + id};
    opts.path_search = false;
    opts.stdin_pipe = true;
    opts.stderr_null = true;
    const auto out = nebula::platform::run_command_capture(opts, input, 10000, 64 * 1024);
    if (out.spawn_failed)
        return result;
    result.status = out.exit_code;
    result.output = out.stdout_data;
    while (!result.output.empty() && (result.output.back() == '\n' || result.output.back() == '\r'))
        result.output.pop_back();
    return result;
}

// Keys are read on every request; ask the helper at most every 30 seconds.
std::mutex cache_mutex;
std::map<std::string, std::pair<std::chrono::steady_clock::time_point, std::string>> cache;

std::string file_key(const std::string& id) {
    try {
        nebula::runtime::CredentialTransaction transaction(key_path(id));
        return transaction.read().value("api_key", "");
    } catch (const std::exception&) {
        return "";
    }
}

} // namespace

bool credential_helper_enabled() {
    return !helper_path().empty();
}

std::string stored_api_key(const std::string& id) {
    if (credential_helper_enabled()) {
        {
            const std::lock_guard lock(cache_mutex);
            const auto found = cache.find(id);
            if (found != cache.end() && std::chrono::steady_clock::now() < found->second.first)
                return found->second.second;
        }
        const auto result = run_helper("get", id);
        // A key saved before the helper was configured still works until replaced.
        const std::string key = result.status == 0 && !result.output.empty() ? result.output : file_key(id);
        const std::lock_guard lock(cache_mutex);
        cache[id] = {std::chrono::steady_clock::now() + std::chrono::seconds(30), key};
        return key;
    }
    return file_key(id);
}

bool save_api_key(const std::string& id, const std::string& api_key) {
    if (api_key.empty() || api_key.find('\n') != std::string::npos)
        return false;
    if (credential_helper_enabled()) {
        if (run_helper("store", id, api_key).status != 0)
            return false;
        {
            const std::lock_guard lock(cache_mutex);
            cache.erase(id);
        }
        // The keychain is now the only copy.
        try {
            nebula::runtime::CredentialTransaction transaction(key_path(id));
            transaction.clear();
        } catch (const std::exception&) {
        }
        return true;
    }
    try {
        nebula::runtime::CredentialTransaction transaction(key_path(id));
        transaction.save(nlohmann::json{{"api_key", api_key}});
        return true;
    } catch (const std::exception&) {
        return false;
    }
}

void clear_api_key(const std::string& id) {
    if (credential_helper_enabled()) {
        run_helper("erase", id);
        const std::lock_guard lock(cache_mutex);
        cache.erase(id);
    }
    nebula::runtime::CredentialTransaction transaction(key_path(id));
    transaction.clear();
}
