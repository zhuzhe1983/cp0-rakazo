#pragma once

#include <atomic>
#include <functional>
#include <string>
#include <utility>
#include <vector>

namespace rakazo {

struct HttpResponse {
    long status_code = 0;
    std::string body;
    std::vector<std::pair<std::string, std::string>> headers;
    std::string error;
    bool cancelled = false;
};

class HttpClient {
public:
    static void global_init();
    static void global_cleanup();

    static HttpResponse request(const std::string &method,
                                const std::string &url,
                                const std::vector<std::string> &headers,
                                const std::string &body,
                                long connect_timeout_ms,
                                long total_timeout_ms,
                                const std::function<bool()> &should_stop,
                                size_t max_body_bytes = 2u * 1024u * 1024u);

    // Streams a POST response body chunk-by-chunk as packets arrive (zero-wait TTS audio).
    // Calls on_headers() once on 2xx before delivering chunks; collects non-2xx body into out_error_body.
    static long stream_post(
        const std::string &url,
        const std::vector<std::string> &headers,
        const std::string &body,
        long connect_timeout_ms,
        long total_timeout_ms,
        const std::function<bool(long status, const std::vector<std::pair<std::string, std::string>> &resp_headers)> &on_headers,
        const std::function<bool(const char *, size_t)> &on_chunk,
        const std::function<bool()> &should_stop,
        std::string &out_error_body,
        std::string &out_error,
        size_t max_bytes = 6u * 1024u * 1024u);

    // Streams an SSE POST endpoint until EOF, error, or should_stop() returns true.
    // Returns HTTP status code (e.g. 200, 401) or 0 on transport failure.
    static long stream_sse(const std::string &url,
                           const std::vector<std::string> &headers,
                           const std::string &body,
                           const std::function<bool(const char *, size_t)> &on_chunk,
                           const std::function<bool()> &should_stop,
                           std::string &out_error);
};

}  // namespace rakazo
