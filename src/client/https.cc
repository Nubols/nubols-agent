#include "client/https.hpp"
#include "client/runtime_client.hpp"
#include <cstdlib>
#include <curl/curl.h>
#include <exception>
#include <memory>

namespace nebula::client {
namespace {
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
    std::unique_ptr<CURL, decltype(&curl_easy_cleanup)> handle(curl_easy_init(), curl_easy_cleanup);
    std::unique_ptr<CURLM, decltype(&curl_multi_cleanup)> multi(curl_multi_init(), curl_multi_cleanup);
    CURL* easy = handle.get();
    if (!easy || !multi)
        throw RuntimeError(0, "Cannot initialize HTTPS");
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
    if (curl_multi_add_handle(multi.get(), easy) != CURLM_OK)
        throw RuntimeError(0, "Cannot start HTTPS request");
    struct Detach {
        CURLM* multi;
        CURL* easy;
        ~Detach() {
            curl_multi_remove_handle(multi, easy);
        }
    } detach{multi.get(), easy};
    int running = 1;
    while (running) {
        if (stopped && stopped())
            throw RuntimeError(0, "Interrupted");
        if (curl_multi_perform(multi.get(), &running) != CURLM_OK ||
            (running && curl_multi_poll(multi.get(), nullptr, 0, stopped ? 40 : 1000, nullptr) != CURLM_OK))
            throw RuntimeError(0, "HTTPS connection failed");
    }
    if (transfer.error)
        std::rethrow_exception(transfer.error);
    int left = 0;
    auto* msg = curl_multi_info_read(multi.get(), &left);
    if (!msg || msg->msg != CURLMSG_DONE)
        throw RuntimeError(0, "HTTPS request did not finish");
    transfer.reply.status = transfer.status();
    transfer.reply.complete = msg->data.result == CURLE_OK;
    if (!transfer.reply.complete && (!receive || !transfer.reply.status))
        throw RuntimeError(0, std::string("Cannot reach the runtime: ") + curl_easy_strerror(msg->data.result));
    return std::move(transfer.reply);
}
} // namespace nebula::client
