#pragma once

#include <atomic>
#include <curl/curl.h>

namespace remote {
// An idle easy transfer can wait about a second between progress callbacks.
// Bound that wait so the worker can join and save the partial answer promptly.
inline CURLcode perform_stream(CURL* curl, const std::atomic<bool>* stop) {
    if (!stop)
        return curl_easy_perform(curl);
    auto* multi = curl_multi_init();
    if (!multi)
        return CURLE_OUT_OF_MEMORY;
    CURLcode result = CURLE_FAILED_INIT;
    if (curl_multi_add_handle(multi, curl) == CURLM_OK) {
        while (true) {
            if (stop->load()) {
                result = CURLE_ABORTED_BY_CALLBACK;
                break;
            }
            int running = 0;
            if (curl_multi_perform(multi, &running) != CURLM_OK)
                break;
            if (!running) {
                int remaining = 0;
                if (auto* message = curl_multi_info_read(multi, &remaining); message && message->msg == CURLMSG_DONE)
                    result = message->data.result;
                break;
            }
#if LIBCURL_VERSION_NUM >= 0x074200
            if (curl_multi_poll(multi, nullptr, 0, 25, nullptr) != CURLM_OK)
#else
            if (curl_multi_wait(multi, nullptr, 0, 25, nullptr) != CURLM_OK)
#endif
                break;
        }
        curl_multi_remove_handle(multi, curl);
    }
    curl_multi_cleanup(multi);
    return result;
}
} // namespace remote
