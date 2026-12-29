#include "remote/model_registry.hpp"
#include "platform/process.hpp"
#include "platform/tls.hpp"

#include "util/allocator.hpp"
#include "util/json.hpp"

#include <curl/curl.h>

#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <functional>
#include <mutex>
#include <sstream>
#include <thread>
#include <vector>

#include "model_registry_snapshot.hpp"

namespace {
using json = nebula::Json;
namespace fs = std::filesystem;

constexpr const char* kDefaultSource = "https://models.dev/api.json";
constexpr long long kRefreshIntervalSeconds = 24 * 60 * 60;
// Short-lived processes (one-off commands, tests) never reach the refresh.
constexpr auto kRefreshDelay = std::chrono::seconds(30);
constexpr auto kRetryInterval = std::chrono::hours(24);
constexpr size_t kMaximumCatalogBytes = 64 * 1024 * 1024;

struct Registry {
    std::mutex mutex;
    bool loaded = false;
    json providers = json::object();
    std::string updated;
    std::string source = "bundled";
    std::string cache_directory;
    bool windows_loaded = false;
    json windows = json::object();
    bool names_loaded = false;
    json names = json::object();
};

Registry& registry() {
    static Registry instance;
    return instance;
}

json read_json_file(const fs::path& path) {
    std::ifstream input(path);
    if (!input)
        return json();
    std::stringstream buffer;
    buffer << input.rdbuf();
    return json::parse(buffer.str(), nullptr, false);
}

bool write_file_atomically(const fs::path& path, const std::string& content) {
    std::error_code error;
    fs::create_directories(path.parent_path(), error);
    const auto temporary = path.string() + ".tmp";
    {
        std::ofstream output(temporary, std::ios::trunc);
        if (!output)
            return false;
        output << content;
        if (!output)
            return false;
    }
    fs::rename(temporary, path, error);
    return !error;
}

bool valid_catalog(const json& catalog) {
    return catalog.is_object() && catalog.contains("providers") && catalog["providers"].is_object() &&
           catalog.value("updated", json()).is_string();
}

// Loads the compiled-in snapshot, then a downloaded copy when it is at least
// as recent. Caller holds the mutex.
void ensure_loaded(Registry& state) {
    if (state.loaded)
        return;
    state.loaded = true;
    const auto bundled = json::parse(kModelRegistrySnapshot, nullptr, false);
    if (valid_catalog(bundled)) {
        state.providers = bundled["providers"];
        state.updated = bundled["updated"].get<std::string>();
        state.source = "bundled";
    }
    if (state.cache_directory.empty())
        return;
    const auto cached = read_json_file(fs::path(state.cache_directory) / "models.json");
    if (valid_catalog(cached) && cached["updated"].get<std::string>() >= state.updated) {
        state.providers = cached["providers"];
        state.updated = cached["updated"].get<std::string>();
        state.source = "downloaded";
    }
}

void ensure_windows_loaded(Registry& state) {
    if (state.windows_loaded || state.cache_directory.empty())
        return;
    state.windows_loaded = true;
    const auto saved = read_json_file(fs::path(state.cache_directory) / "context-windows.json");
    if (saved.is_object())
        for (const auto& [key, value] : saved.items())
            if (value.is_number_integer() && value.get<long long>() > 0 && value.get<long long>() < INT32_MAX)
                state.windows[key] = value;
}

// models.dev providers to search, in order, for a Nubols provider.
std::vector<std::string> provider_registry_ids(const std::string& provider) {
    if (provider == "anthropic" || provider == "claude-agent")
        return {"anthropic"};
    if (provider == "openai" || provider == "openai-chatgpt" || provider == "codex")
        return {"openai"};
    if (provider == "opencode-go")
        return {"opencode-go"};
    // Azure deployments are often named after the OpenAI model they serve.
    if (provider == "azure")
        return {"azure", "openai"};
    if (provider == "google-vertex")
        return {"google-vertex", "google-vertex-anthropic"};
    if (provider == "amazon-bedrock")
        return {"amazon-bedrock"};
    return {};
}

std::vector<std::string> model_candidates(const std::string& provider, std::string model) {
    const auto prefix = provider + "/";
    if (model.rfind(prefix, 0) == 0)
        model.erase(0, prefix.size());
    if (const auto option = model.find('['); option != std::string::npos)
        model.erase(option);
    std::vector<std::string> candidates{model};
    if (const auto slash = model.rfind('/'); slash != std::string::npos && slash + 1 < model.size())
        candidates.push_back(model.substr(slash + 1));
    return candidates;
}

std::string window_key(const std::string& provider, const std::string& model) {
    const auto prefix = provider + "/";
    return provider + "/" + (model.rfind(prefix, 0) == 0 ? model.substr(prefix.size()) : model);
}

std::string today() {
    const auto now = std::time(nullptr);
    std::tm local = nebula::platform::utc_time(now);
    char buffer[16];
    std::strftime(buffer, sizeof(buffer), "%Y-%m-%d", &local);
    return buffer;
}

struct Refresher {
    std::mutex mutex;
    std::atomic<bool> stop{false};
    std::atomic<bool> running{false};
    bool enabled = false;
    std::chrono::steady_clock::time_point enabled_at;
    std::chrono::steady_clock::time_point attempted_at;
    bool attempted = false;
    std::thread worker;

    ~Refresher() {
        cancel();
    }
    void cancel() {
        stop = true;
        std::thread finished;
        {
            const std::lock_guard lock(mutex);
            finished = std::move(worker);
        }
        if (finished.joinable())
            finished.join();
    }
};

Refresher& refresher() {
    static Refresher instance;
    return instance;
}

size_t collect_header(char* data, size_t size, size_t count, void* target) {
    std::string line(data, size * count);
    const std::string name = "etag:";
    if (line.size() > name.size()) {
        std::string lower = line.substr(0, name.size());
        for (auto& ch : lower)
            ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
        if (lower == name) {
            auto value = line.substr(name.size());
            const auto first = value.find_first_not_of(" \t");
            const auto last = value.find_last_not_of(" \t\r\n");
            *static_cast<std::string*>(target) = first == std::string::npos ? "" : value.substr(first, last - first + 1);
        }
    }
    return size * count;
}

// Keeps a models.dev price set (USD per million tokens), or null when it has
// no input and output price. Mirrors cost() in scripts/update-model-registry.py.
json price_set(const json& source) {
    if (!source.is_object())
        return json();
    json out = json::object();
    for (const char* key : {"input", "output", "cache_read", "cache_write"})
        if (source.contains(key) && source[key].is_number() && source[key].get<double>() >= 0)
            out[key] = source[key];
    return out.contains("input") && out.contains("output") ? out : json();
}

json trim_cost(const json& source) {
    auto base = price_set(source);
    if (base.is_null())
        return json();
    json tiers = json::array();
    for (const auto& tier : source.value("tiers", json::array())) {
        const auto info = tier.is_object() ? tier.value("tier", json::object()) : json::object();
        auto prices = price_set(tier);
        if (!info.is_object() || info.value("type", "") != "context" || !info.value("size", json()).is_number_integer() ||
            info["size"].get<long long>() <= 0 || prices.is_null())
            continue;
        prices["above"] = info["size"];
        tiers.push_back(std::move(prices));
    }
    if (tiers.empty())
        if (auto legacy = price_set(source.value("context_over_200k", json())); !legacy.is_null()) {
            legacy["above"] = 200000;
            tiers.push_back(std::move(legacy));
        }
    if (!tiers.empty()) {
        std::sort(tiers.begin(), tiers.end(), [](const json& a, const json& b) {
            return a["above"] < b["above"];
        });
        base["tiers"] = std::move(tiers);
    }
    return base;
}

// Walks one JSON object as its text arrives and hands over the members that are
// objects, one at a time, without holding the rest.
class ObjectMembers {
public:
    using Wanted = std::function<bool(const std::string& key)>;
    using Member = std::function<void(const std::string& key, const std::string& text)>;
    ObjectMembers(Wanted wanted, Member member)
        : wanted_(std::move(wanted))
        , member_(std::move(member)) {}

    void feed(const char* data, size_t size) {
        for (size_t i = 0; i < size && !broken_; ++i)
            next(data[i]);
    }
    // The object was closed and nothing but space followed it.
    bool complete() const {
        return closed_ && !broken_;
    }

private:
    void next(char ch) {
        if (keep_)
            text_ += ch;
        if (quoted_) {
            if (escaped_)
                escaped_ = false;
            else if (ch == '\\')
                escaped_ = true;
            else if (ch == '"')
                quoted_ = false;
            if (quoted_ && depth_ == 1 && !value_)
                key_ += ch;
            return;
        }
        if (ch == ' ' || ch == '\n' || ch == '\r' || ch == '\t')
            return;
        if (closed_ || (depth_ == 0 && ch != '{')) {
            broken_ = true;
        } else if (ch == '"') {
            quoted_ = true;
            if (depth_ == 1 && !value_)
                key_.clear();
        } else if (ch == '{' || ch == '[') {
            if (depth_++ == 1 && value_ && ch == '{' && wanted_(key_)) {
                keep_ = true;
                text_ = ch;
            }
        } else if (ch == '}' || ch == ']') {
            if (--depth_ == 0)
                closed_ = true;
            else if (depth_ == 1 && keep_) {
                keep_ = false;
                member_(key_, text_);
            }
        } else if (depth_ == 1 && (ch == ':' || ch == ',')) {
            value_ = ch == ':';
        }
    }

    Wanted wanted_;
    Member member_;
    std::string key_, text_;
    size_t depth_ = 0;
    bool quoted_ = false, escaped_ = false, value_ = false, keep_ = false, closed_ = false, broken_ = false;
};

json trim_model(const json& model) {
    const auto limit = model.is_object() ? model.value("limit", json::object()) : json::object();
    json kept = json::object();
    if (!limit.is_object())
        return kept;
    for (const char* key : {"context", "input", "output"})
        if (limit.contains(key) && limit[key].is_number() && limit[key].get<double>() > 0 && limit[key].get<double>() < INT32_MAX)
            kept[key] = static_cast<int>(limit[key].get<double>());
    if (!kept.contains("context"))
        return json::object();
    if (auto cost = trim_cost(model.value("cost", json())); !cost.is_null())
        kept["cost"] = std::move(cost);
    return kept;
}

// Keeps what Nubols uses of the models.dev catalog while it downloads. The
// whole catalog is several MB of text and many times that as values.
class CatalogTrimmer {
public:
    CatalogTrimmer()
        : bundled_(json::parse(kModelRegistrySnapshot, nullptr, false))
        , catalog_(
              [this](const std::string& provider) {
                  return valid_catalog(bundled_) && bundled_["providers"].contains(provider);
              },
              [this](const std::string& provider, const std::string& text) {
                  add(provider, text);
              }) {}

    void feed(const char* data, size_t size) {
        catalog_.feed(data, size);
    }

    std::string finish(const std::string& updated) {
        if (!catalog_.complete() || damaged_)
            providers_ = json::object();
        return json{{"source", kDefaultSource}, {"updated", updated}, {"providers", std::move(providers_)}}.dump();
    }

private:
    void add(const std::string& provider, const std::string& text) {
        json models = json::object();
        ObjectMembers each_model(
            [](const std::string&) {
                return true;
            },
            [&](const std::string& id, const std::string& model_text) {
                const auto model = json::parse(model_text, nullptr, false);
                damaged_ = damaged_ || model.is_discarded();
                if (auto kept = trim_model(model); !kept.empty())
                    models[id] = std::move(kept);
            });
        ObjectMembers members(
            [](const std::string& key) {
                return key == "models";
            },
            [&](const std::string&, const std::string& models_text) {
                each_model.feed(models_text.data(), models_text.size());
            });
        members.feed(text.data(), text.size());
        if (!models.empty())
            providers_[provider] = std::move(models);
    }

    json bundled_;
    json providers_ = json::object();
    ObjectMembers catalog_;
    bool damaged_ = false;
};

struct CatalogDownload {
    CatalogTrimmer trimmer;
    size_t size = 0;
};

size_t collect(char* data, size_t size, size_t count, void* target) {
    auto* download = static_cast<CatalogDownload*>(target);
    download->size += size * count;
    if (download->size > kMaximumCatalogBytes)
        return 0;
    download->trimmer.feed(data, size * count);
    return size * count;
}

// Downloads and installs the catalog when the cached copy is due. Returns
// false on any failure; the previous data stays in use.
bool refresh_now(const std::string& url, bool force, const std::atomic<bool>* stop, std::string* error) {
    std::string cache_directory;
    {
        auto& state = registry();
        const std::lock_guard lock(state.mutex);
        cache_directory = state.cache_directory;
    }
    if (cache_directory.empty()) {
        if (error)
            *error = "model registry cache directory is not configured";
        return false;
    }
    const auto meta_path = fs::path(cache_directory) / "models.meta.json";
    auto meta = read_json_file(meta_path);
    if (!meta.is_object())
        meta = json::object();
    const auto now = static_cast<long long>(std::time(nullptr));
    if (!force && now - meta.value("checked_at", 0LL) < kRefreshIntervalSeconds)
        return true;

    CURL* curl = curl_easy_init();
    nebula::platform::configure_curl_tls(curl);
    if (!curl)
        return false;
    CatalogDownload download;
    std::string etag;
    curl_slist* headers = nullptr;
    const auto previous_etag = meta.value("etag", std::string());
    if (!previous_etag.empty() && fs::exists(fs::path(cache_directory) / "models.json"))
        headers = curl_slist_append(headers, ("If-None-Match: " + previous_etag).c_str());
    curl_easy_setopt(curl, CURLOPT_URL, url.c_str());
    curl_easy_setopt(curl, CURLOPT_HTTPHEADER, headers);
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, collect);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, &download);
    curl_easy_setopt(curl, CURLOPT_HEADERFUNCTION, collect_header);
    curl_easy_setopt(curl, CURLOPT_HEADERDATA, &etag);
    curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 1L);
    curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, 10L);
    curl_easy_setopt(curl, CURLOPT_TIMEOUT, 120L);
    curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);
    curl_easy_setopt(curl, CURLOPT_ACCEPT_ENCODING, "");
    curl_easy_setopt(curl, CURLOPT_USERAGENT, "nubols-model-registry");
    if (stop) {
        curl_easy_setopt(curl, CURLOPT_NOPROGRESS, 0L);
        curl_easy_setopt(curl, CURLOPT_XFERINFODATA, stop);
        curl_easy_setopt(
            curl, CURLOPT_XFERINFOFUNCTION, +[](void* flag, curl_off_t, curl_off_t, curl_off_t, curl_off_t) -> int {
                return static_cast<const std::atomic<bool>*>(flag)->load() ? 1 : 0;
            });
    }
    const auto result = curl_easy_perform(curl);
    long status = 0;
    curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &status);
    curl_slist_free_all(headers);
    curl_easy_cleanup(curl);
    if (result != CURLE_OK || (status != 200 && status != 304)) {
        if (error)
            *error = result != CURLE_OK ? curl_easy_strerror(result) : "HTTP " + std::to_string(status);
        return false;
    }
    if (status == 200) {
        const auto trimmed = download.trimmer.finish(today());
        const auto parsed = json::parse(trimmed, nullptr, false);
        if (!valid_catalog(parsed) || parsed["providers"].empty() ||
            !write_file_atomically(fs::path(cache_directory) / "models.json", trimmed)) {
            if (error)
                *error = "the downloaded catalog was not usable";
            return false;
        }
        auto& state = registry();
        const std::lock_guard lock(state.mutex);
        state.providers = parsed["providers"];
        state.updated = parsed["updated"].get<std::string>();
        state.source = "downloaded";
        state.loaded = true;
    }
    meta["checked_at"] = now;
    if (!etag.empty())
        meta["etag"] = etag;
    write_file_atomically(meta_path, meta.dump());
    return true;
}

} // namespace

bool refresh_model_registry(const std::string& url, bool force, std::string* error) {
    return refresh_now(url, force, nullptr, error);
}

void configure_model_registry(const std::string& cache_directory) {
    auto& state = registry();
    const std::lock_guard lock(state.mutex);
    state.cache_directory = cache_directory;
    state.loaded = false;
    state.windows_loaded = false;
    state.windows = json::object();
}

namespace {
// The catalog entry for a Nubols provider and model, and the models.dev
// provider it came from. Caller holds the registry mutex.
std::pair<json, std::string> find_entry(Registry& state, const std::string& provider, const std::string& model) {
    ensure_loaded(state);
    for (const auto& registry_provider : provider_registry_ids(provider)) {
        const auto models = state.providers.find(registry_provider);
        if (models == state.providers.end() || !models->is_object())
            continue;
        for (const auto& candidate : model_candidates(provider, model)) {
            const auto found = models->find(candidate);
            if (found != models->end() && found->is_object())
                return {*found, registry_provider};
        }
    }
    return {json(), ""};
}

// Maps one models.dev price set onto Nubols' per-million rate fields.
// Anthropic models also price one-hour cache writes, at twice the input rate
// (https://platform.claude.com/docs/en/about-claude/pricing); the catalog's
// single cache_write price is the five-minute rate.
json nebula_rates(const json& prices, bool anthropic) {
    json rates = {{"input_per_million", prices.value("input", 0.0)}, {"output_per_million", prices.value("output", 0.0)}};
    if (prices.contains("cache_read"))
        rates["cached_input_per_million"] = prices["cache_read"];
    if (prices.contains("cache_write")) {
        if (anthropic) {
            rates["cache_write_5m_per_million"] = prices["cache_write"];
            rates["cache_write_1h_per_million"] = 2 * prices.value("input", 0.0);
        } else {
            rates["cache_write_input_per_million"] = prices["cache_write"];
        }
    }
    return rates;
}
} // namespace

std::optional<ModelLimits> registry_model_limits(const std::string& provider, const std::string& model) {
    auto& state = registry();
    const std::lock_guard lock(state.mutex);
    const auto [found, ignored] = find_entry(state, provider, model);
    if (!found.is_object())
        return std::nullopt;
    ModelLimits limits;
    limits.context = found.value("context", 0);
    limits.input = found.value("input", 0);
    limits.output = found.value("output", 0);
    if (limits.context <= 0)
        return std::nullopt;
    return limits;
}

nebula::Json registry_model_prices(const std::string& provider, const std::string& model) {
    auto& state = registry();
    const std::lock_guard lock(state.mutex);
    const auto [found, registry_provider] = find_entry(state, provider, model);
    const auto cost = found.is_object() ? found.value("cost", json()) : json();
    if (!cost.is_object() || !cost.value("input", json()).is_number() || !cost.value("output", json()).is_number())
        return json::object();
    std::string bare = model_candidates(provider, model).front();
    const bool anthropic = registry_provider == "anthropic" || registry_provider == "google-vertex-anthropic" ||
                           (registry_provider == "amazon-bedrock" && bare.find("anthropic.") != std::string::npos);
    json pricing = nebula_rates(cost, anthropic);
    pricing["currency"] = "USD";
    pricing["source"] = "models.dev " + state.source + " " + state.updated;
    if (cost.contains("tiers") && cost["tiers"].is_array()) {
        json tiers = json::array();
        for (const auto& tier : cost["tiers"]) {
            if (!tier.is_object() || !tier.value("above", json()).is_number_integer() || !tier.value("input", json()).is_number() ||
                !tier.value("output", json()).is_number())
                continue;
            auto rates = nebula_rates(tier, anthropic);
            rates["above_input_tokens"] = tier["above"];
            tiers.push_back(std::move(rates));
        }
        if (!tiers.empty())
            pricing["context_tiers"] = std::move(tiers);
    }
    return pricing;
}

namespace {
std::string name_key(const std::string& model) {
    const auto slash = model.rfind('/');
    return slash == std::string::npos ? model : model.substr(slash + 1);
}

void ensure_names_loaded(Registry& state) {
    if (state.names_loaded || state.cache_directory.empty())
        return;
    state.names_loaded = true;
    const auto saved = read_json_file(fs::path(state.cache_directory) / "model-names.json");
    if (saved.is_object())
        for (const auto& [key, value] : saved.items())
            if (value.is_string() && !value.get<std::string>().empty())
                state.names[key] = value;
}
} // namespace

void remember_model_names(const std::vector<std::pair<std::string, std::string>>& slug_and_name) {
    auto& state = registry();
    const std::lock_guard lock(state.mutex);
    ensure_names_loaded(state);
    bool changed = false;
    for (const auto& [slug, name] : slug_and_name) {
        const auto key = name_key(slug);
        if (key.empty() || name.empty() || name == key || state.names.value(key, "") == name)
            continue;
        state.names[key] = name;
        changed = true;
    }
    if (changed && !state.cache_directory.empty())
        write_file_atomically(fs::path(state.cache_directory) / "model-names.json", state.names.dump(2));
}

std::string remembered_model_name(const std::string& model) {
    auto& state = registry();
    const std::lock_guard lock(state.mutex);
    ensure_names_loaded(state);
    // Names saved by earlier versions still have the dash.
    return clean_model_name(state.names.value(name_key(model), ""));
}

std::string clean_model_name(std::string name) {
    if (name.rfind("GPT-", 0) == 0)
        std::replace(name.begin() + 4, name.end(), '-', ' ');
    return name;
}

int remembered_context_window(const std::string& provider, const std::string& model) {
    auto& state = registry();
    const std::lock_guard lock(state.mutex);
    ensure_windows_loaded(state);
    return state.windows.value(window_key(provider, model), 0);
}

void remember_context_window(const std::string& provider, const std::string& model, int tokens) {
    if (tokens <= 0 || model.empty())
        return;
    auto& state = registry();
    const std::lock_guard lock(state.mutex);
    ensure_windows_loaded(state);
    const auto key = window_key(provider, model);
    if (state.windows.value(key, 0) == tokens)
        return;
    state.windows[key] = tokens;
    if (!state.cache_directory.empty())
        write_file_atomically(fs::path(state.cache_directory) / "context-windows.json", state.windows.dump(2));
}

std::string model_registry_source() {
    auto& state = registry();
    const std::lock_guard lock(state.mutex);
    ensure_loaded(state);
    return state.source + " " + state.updated;
}

void enable_model_registry_refresh(bool enabled) {
    const char* setting = std::getenv("NUBOLS_MODELS_FETCH");
    auto& worker = refresher();
    const std::lock_guard lock(worker.mutex);
    worker.enabled = enabled && !(setting && std::string(setting) == "0");
    worker.enabled_at = std::chrono::steady_clock::now();
    worker.stop = false;
}

void model_registry_activity() {
    auto& worker = refresher();
    const std::lock_guard lock(worker.mutex);
    const auto now = std::chrono::steady_clock::now();
    if (!worker.enabled || worker.stop || worker.running || now - worker.enabled_at < kRefreshDelay ||
        (worker.attempted && now - worker.attempted_at < kRetryInterval))
        return;
    worker.attempted = true;
    worker.attempted_at = now;
    if (worker.worker.joinable())
        worker.worker.join(); // The previous refresh has finished (running is false).
    const char* configured = std::getenv("NUBOLS_MODELS_URL");
    const std::string url = configured && *configured ? configured : kDefaultSource;
    worker.running = true;
    worker.worker = std::thread([url, &worker] {
        (void)refresh_now(url, false, &worker.stop, nullptr);
        nebula::trim_process_memory();
        worker.running = false;
    });
}

void stop_model_registry_refresh() {
    refresher().cancel();
}

std::string trim_model_catalog(const std::string& catalog_json, const std::string& updated) {
    CatalogTrimmer trimmer;
    trimmer.feed(catalog_json.data(), catalog_json.size());
    return trimmer.finish(updated);
}
