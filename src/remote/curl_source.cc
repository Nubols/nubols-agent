#include "remote/curl_source.hpp"
#include "platform/tls.hpp"
#include "remote/model_catalog.hpp"
#include "remote/stream_parser.hpp"
#include "remote/stream_transfer.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <curl/curl.h>
#include <mutex>
#include <queue>
#include <thread>

class CurlSource : public EventSource {
private:
    std::queue<Event> events;
    std::mutex mtx;
    std::condition_variable cv;

    bool done = false;

    StreamParser parser;
    std::string raw_body;
    std::thread worker;

    std::atomic<bool>* stop_flag;

public:
    CurlSource(const std::string& url, const std::string& payload, std::atomic<bool>* stop_flag)
        : stop_flag(stop_flag) {
        worker = std::thread([this, url, payload, stop_flag]() {
            CURL* curl = curl_easy_init();
            nebula::platform::configure_curl_tls(curl);
            if (!curl) {
                std::lock_guard<std::mutex> lock(mtx);
                events.push(Event::error_event("curl: failed to initialize request", true));
                done = true;
                cv.notify_one();
                return;
            }

            struct curl_slist* headers = nullptr;
            headers = curl_slist_append(headers, "Content-Type: application/json");

            curl_easy_setopt(curl, CURLOPT_URL, url.c_str());
            curl_easy_setopt(curl, CURLOPT_POSTFIELDS, payload.c_str());
            curl_easy_setopt(curl, CURLOPT_HTTPHEADER, headers);

            curl_easy_setopt(curl, CURLOPT_WRITEDATA, this);
            curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);
            curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT_MS, 15000L);
            curl_easy_setopt(curl, CURLOPT_LOW_SPEED_LIMIT, 1L);
            curl_easy_setopt(curl, CURLOPT_LOW_SPEED_TIME, 180L);
            curl_easy_setopt(curl, CURLOPT_TCP_KEEPALIVE, 1L);

            // Let libcurl periodically check for cancellation even if no bytes arrive.
            curl_easy_setopt(curl, CURLOPT_NOPROGRESS, 0L);
            curl_easy_setopt(
                curl, CURLOPT_XFERINFOFUNCTION, +[](void* clientp, curl_off_t, curl_off_t, curl_off_t, curl_off_t) -> int {
                    auto* self = static_cast<CurlSource*>(clientp);
                    if (self->stop_flag && self->stop_flag->load()) {
                        return 1; // abort transfer
                    }
                    return 0;
                });
            curl_easy_setopt(curl, CURLOPT_XFERINFODATA, this);

            // ---------------- STREAM CALLBACK ----------------
            curl_easy_setopt(
                curl, CURLOPT_WRITEFUNCTION, +[](char* ptr, size_t size, size_t nmemb, void* userdata) -> size_t {
                    auto* self = static_cast<CurlSource*>(userdata);
                    size_t len = size * nmemb;

                    if (self->stop_flag && self->stop_flag->load()) {
                        return 0; // abort curl
                    }

                    std::string chunk(ptr, len);
                    constexpr std::size_t kMaxCapturedBody = 64 * 1024;
                    if (self->raw_body.size() < kMaxCapturedBody) {
                        self->raw_body.append(chunk, 0, kMaxCapturedBody - self->raw_body.size());
                    }

                    auto evs = self->parser.feed(chunk);
                    if (!evs.empty()) {
                        std::lock_guard<std::mutex> lock(self->mtx);
                        for (auto& ev : evs)
                            self->events.push(std::move(ev));
                        self->cv.notify_one();
                    }

                    return len;
                });

            CURLcode result = remote::perform_stream(curl, stop_flag);
            char* requested = nullptr;
            curl_easy_getinfo(curl, CURLINFO_EFFECTIVE_URL, &requested);
            long http_status = 0;
            curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &http_status);
            curl_off_t retry_after_seconds = 0; // 64 bits, as curl writes it; long has 32 on Windows
#if LIBCURL_VERSION_NUM >= 0x074200
            curl_easy_getinfo(curl, CURLINFO_RETRY_AFTER, &retry_after_seconds);
#endif

            // ---------------- FINALIZE ----------------
            if (stop_flag && stop_flag->load()) {
                // User interrupted — push nothing, runner returns cleanly to REPL.
            } else if (result != CURLE_OK) {
                std::lock_guard<std::mutex> lock(mtx);
                events.push(Event::error_event(connection_error(requested ? requested : "", result), true));
            } else if (http_status >= 400) {
                const bool retryable = http_status == 408 || http_status == 409 || http_status == 425 || http_status == 429 ||
                                       http_status == 500 || http_status == 502 || http_status == 503 || http_status == 504;
                std::lock_guard<std::mutex> lock(mtx);
                events.push(Event::error_event("HTTP " + std::to_string(http_status) + ": " + raw_body, retryable,
                                               std::max<curl_off_t>(0, retry_after_seconds) * 1000LL, static_cast<int>(http_status)));
            } else {
                auto evs = parser.finalize();
                if (!evs.empty()) {
                    std::lock_guard<std::mutex> lock(mtx);
                    for (auto& ev : evs)
                        events.push(std::move(ev));
                }
            }

            curl_slist_free_all(headers);
            curl_easy_cleanup(curl);

            {
                std::lock_guard<std::mutex> lock(mtx);
                done = true;
                cv.notify_one();
            }
        });
    }

    ~CurlSource() override {
        if (worker.joinable())
            worker.join();
    }

    std::optional<Event> next() override {
        std::unique_lock<std::mutex> lock(mtx);

        // Periodic wakeups make SIGINT cancellation responsive even without notifications.
        while (events.empty() && !done && !(stop_flag && stop_flag->load())) {
            cv.wait_for(lock, std::chrono::milliseconds(100));
        }

        if (!events.empty()) {
            Event ev = events.front();
            events.pop();
            return ev;
        }

        return std::nullopt;
    }
};

std::unique_ptr<EventSource> make_curl_source(const std::string& url, const std::string& payload_json, std::atomic<bool>* stop_flag) {
    return std::make_unique<CurlSource>(url, payload_json, stop_flag);
}
