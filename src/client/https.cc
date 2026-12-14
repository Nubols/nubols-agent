#include "client/https.hpp"
#include "platform/tls.hpp"
#include "client/runtime_client.hpp"
#include <cstdlib>
#include <curl/curl.h>
#include <exception>
#include <memory>
#include <mutex>
#include <vector>

namespace nebula::client {
namespace {
struct ReusableHandle {
    CURLM* multi = nullptr;
    CURL* easy = nullptr;
    void destroy() {
        if (easy)
            curl_easy_cleanup(easy);
        if (multi)
            curl_multi_cleanup(multi);
        easy = nullptr;
        multi = nullptr;
    }
};

struct HandlePool {
    std::mutex mutex;
    std::mutex share_locks[CURL_LOCK_DATA_LAST];
    CURLSH* share = nullptr;
    std::vector<ReusableHandle> idle;

    static void lock_cb(CURL*, curl_lock_data data, curl_lock_access, void* userptr) {
        auto* self = static_cast<HandlePool*>(userptr);
        if (data >= 0 && data < CURL_LOCK_DATA_LAST)
            self->share_locks[data].lock();
    }
    static void unlock_cb(CURL*, curl_lock_data data, void* userptr) {
        auto* self = static_cast<HandlePool*>(userptr);
        if (data >= 0 && data < CURL_LOCK_DATA_LAST)
            self->share_locks[data].unlock();
    }

    HandlePool() {
        share = curl_share_init();
        if (share) {
            curl_share_setopt(share, CURLSHOPT_USERDATA, this);
            curl_share_setopt(share, CURLSHOPT_LOCKFUNC, &HandlePool::lock_cb);
            curl_share_setopt(share, CURLSHOPT_UNLOCKFUNC, &HandlePool::unlock_cb);
            curl_share_setopt(share, CURLSHOPT_SHARE, CURL_LOCK_DATA_DNS);
            curl_share_setopt(share, CURLSHOPT_SHARE, CURL_LOCK_DATA_SSL_SESSION);
        }
    }
    ~HandlePool() {
        std::lock_guard<std::mutex> lock(mutex);
        for (auto& item : idle)
            item.destroy();
        if (share)
            curl_share_cleanup(share);
    }
    ReusableHandle acquire() {
        {
            std::lock_guard<std::mutex> lock(mutex);
            if (!idle.empty()) {
                auto item = idle.back();
                idle.pop_back();
                curl_easy_reset(item.easy);
                nebula::platform::configure_curl_tls(item.easy);
                return item;
            }
        }
        ReusableHandle item{curl_multi_init(), curl_easy_init()};
        if (!item.multi || !item.easy) {
            item.destroy();
            throw RuntimeError(0, "Cannot initialize HTTPS");
        }
        nebula::platform::configure_curl_tls(item.easy);
        return item;
    }
    void release(ReusableHandle item, bool keep) {
        if (!keep) {
            item.destroy();
            return;
        }
        std::lock_guard<std::mutex> lock(mutex);
        if (idle.size() < 4)
            idle.push_back(item);
        else
            item.destroy();
    }
};

HandlePool& pool() {
    static HandlePool instance;
    return instance;
}

struct Transfer {
    CURL* handle;
    const Receiver& receive;
    HttpsReply reply;
    std::exception_ptr error;

    int status() const {
        long code = 0;
        curl_easy_getinfo(handle, CURLINFO_RESPONSE_CODE, &code);
        return static_cast<int>(code);
    }

    static size_t write(char* data, size_t size, size_t count, void* context) noexcept {
        auto& self = *static_cast<Transfer*>(context);
        const size_t length = size * count;
        try {
            const int code = self.status();
            if (self.receive && code >= 200 && code < 300)
                return self.receive(data, length) ? length : 0;
            if (self.reply.body.size() + length > (code >= 200 && code < 300 ? 128U * 1024 * 1024 : 65536U))
                return 0;
            self.reply.body.append(data, length);
            return length;
        } catch (...) {
            self.error = std::current_exception();
            return 0;
        }
    }
};
} // namespace

HttpsReply https_request(const Endpoint& endpoint, const std::string& method, const std::string& path, const std::string& body,
                         const std::string& type, const std::function<bool()>& stopped, const Receiver& receive) {
    struct Guard {
        ReusableHandle handle;
        bool keep = false;
        ~Guard() {
            pool().release(handle, keep);
        }
    } guard{pool().acquire(), false};
    CURL* easy = guard.handle.easy;
    CURLM* multi = guard.handle.multi;
    Transfer transfer{easy, receive, {}, {}};
    const auto url = endpoint.https_base + path;
    if (url.compare(0, 8, "https://") != 0 || endpoint.token.find_first_of("\r\n") != std::string::npos)
        throw RuntimeError(0, "Invalid HTTPS connection");
    std::unique_ptr<curl_slist, decltype(&curl_slist_free_all)> headers(nullptr, curl_slist_free_all);
    auto add = [&](const std::string& value) {
        auto* next = curl_slist_append(headers.get(), value.c_str());
        if (!next)
            throw RuntimeError(0, "Cannot prepare HTTPS request");
        headers.release();
        headers.reset(next);
    };
    if (!endpoint.token.empty())
        add("Authorization: Bearer " + endpoint.token);
    if (!type.empty())
        add("Content-Type: " + type);
    auto set = [&](CURLoption option, auto value) {
        if (curl_easy_setopt(easy, option, value) != CURLE_OK)
            throw RuntimeError(0, "Cannot configure HTTPS request");
    };
    set(CURLOPT_URL, url.c_str());
    if (const char* ca = std::getenv("SSL_CERT_FILE"); ca && *ca)
        set(CURLOPT_CAINFO, ca);
    if (pool().share)
        set(CURLOPT_SHARE, pool().share);
    set(CURLOPT_ACCEPT_ENCODING, "");
    // Prefer HTTP/2 over TLS when libcurl was built with nghttp2; fall back cleanly to HTTP/1.1 otherwise.
    (void)curl_easy_setopt(easy, CURLOPT_HTTP_VERSION, static_cast<long>(CURL_HTTP_VERSION_2TLS));
    set(CURLOPT_TCP_KEEPALIVE, 1L);
    set(CURLOPT_TCP_KEEPIDLE, 30L);
    set(CURLOPT_TCP_KEEPINTVL, 15L);
    set(CURLOPT_NOSIGNAL, 1L);
    set(CURLOPT_CONNECTTIMEOUT, 10L);
    set(CURLOPT_LOW_SPEED_LIMIT, 1L);
    set(CURLOPT_LOW_SPEED_TIME, stopped && !receive ? 86400L : 120L);
    set(CURLOPT_HTTPHEADER, headers.get());
    set(CURLOPT_CUSTOMREQUEST, method.c_str());
    set(CURLOPT_WRITEFUNCTION, &Transfer::write);
    set(CURLOPT_WRITEDATA, &transfer);
    if (method != "GET" && method != "DELETE") {
        set(CURLOPT_POSTFIELDSIZE_LARGE, static_cast<curl_off_t>(body.size()));
        set(CURLOPT_POSTFIELDS, body.c_str());
    }
    // Keep certificate and host checks enabled. Never follow a redirect with credentials.
    if (curl_multi_add_handle(multi, easy) != CURLM_OK)
        throw RuntimeError(0, "Cannot start HTTPS request");
    struct Detach {
        CURLM* multi;
        CURL* easy;
        ~Detach() {
            curl_multi_remove_handle(multi, easy);
        }
    } detach{multi, easy};
    int running = 1;
    while (running) {
        if (stopped && stopped())
            throw RuntimeError(0, "Interrupted");
        if (curl_multi_perform(multi, &running) != CURLM_OK ||
            (running && curl_multi_poll(multi, nullptr, 0, stopped ? 40 : 1000, nullptr) != CURLM_OK))
            throw RuntimeError(0, "HTTPS connection failed");
    }
    if (transfer.error)
        std::rethrow_exception(transfer.error);
    int left = 0;
    auto* msg = curl_multi_info_read(multi, &left);
    if (!msg || msg->msg != CURLMSG_DONE)
        throw RuntimeError(0, "HTTPS request did not finish");
    transfer.reply.status = transfer.status();
    transfer.reply.complete = msg->data.result == CURLE_OK;
    if (!transfer.reply.complete && (!receive || !transfer.reply.status))
        throw RuntimeError(0, std::string("Cannot reach the runtime: ") + curl_easy_strerror(msg->data.result));
    guard.keep = transfer.reply.complete;
    return std::move(transfer.reply);
}
} // namespace nebula::client
