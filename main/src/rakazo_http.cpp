#include "rakazo_http.h"

#include <curl/curl.h>
#include <cstring>

namespace rakazo {
namespace {

struct RequestCtx {
    HttpResponse *resp = nullptr;
    size_t max_bytes = 0;
    const std::function<bool()> *should_stop = nullptr;
    bool overflow = false;
};

size_t write_body_cb(char *ptr, size_t size, size_t nmemb, void *userdata) {
    auto *ctx = static_cast<RequestCtx *>(userdata);
    size_t total = size * nmemb;
    if (ctx->should_stop && *ctx->should_stop && (*ctx->should_stop)()) {
        ctx->resp->cancelled = true;
        return 0;
    }
    if (ctx->resp->body.size() + total > ctx->max_bytes) {
        ctx->overflow = true;
        return 0;
    }
    ctx->resp->body.append(ptr, total);
    return total;
}

size_t header_cb(char *buffer, size_t size, size_t nitems, void *userdata) {
    auto *ctx = static_cast<RequestCtx *>(userdata);
    size_t total = size * nitems;
    std::string line(buffer, total);
    while (!line.empty() && (line.back() == '\r' || line.back() == '\n')) {
        line.pop_back();
    }
    size_t colon = line.find(':');
    if (colon != std::string::npos && colon > 0) {
        std::string key = line.substr(0, colon);
        size_t vstart = colon + 1;
        while (vstart < line.size() && (line[vstart] == ' ' || line[vstart] == '\t')) ++vstart;
        ctx->resp->headers.emplace_back(std::move(key), line.substr(vstart));
    }
    return total;
}

int progress_cb(void *clientp, curl_off_t, curl_off_t, curl_off_t, curl_off_t) {
    auto *stop_fn = static_cast<const std::function<bool()> *>(clientp);
    if (stop_fn && *stop_fn && (*stop_fn)()) return 1;
    return 0;
}

struct SseCtx {
    const std::function<bool(const char *, size_t)> *on_chunk = nullptr;
    const std::function<bool()> *should_stop = nullptr;
    bool aborted = false;
};

size_t sse_write_cb(char *ptr, size_t size, size_t nmemb, void *userdata) {
    auto *ctx = static_cast<SseCtx *>(userdata);
    size_t total = size * nmemb;
    if (ctx->should_stop && *ctx->should_stop && (*ctx->should_stop)()) {
        ctx->aborted = true;
        return 0;
    }
    if (ctx->on_chunk && *ctx->on_chunk && !(*ctx->on_chunk)(ptr, total)) {
        ctx->aborted = true;
        return 0;
    }
    return total;
}

struct StreamPostCtx {
    CURL *curl = nullptr;
    std::vector<std::pair<std::string, std::string>> headers;
    std::string *error_body = nullptr;
    size_t max_bytes = 0;
    size_t received = 0;
    long status = 0;
    bool headers_notified = false;
    bool aborted = false;
    bool overflow = false;
    const std::function<bool(long, const std::vector<std::pair<std::string, std::string>> &)> *on_headers = nullptr;
    const std::function<bool(const char *, size_t)> *on_chunk = nullptr;
    const std::function<bool()> *should_stop = nullptr;
};

size_t stream_post_header_cb(char *buffer, size_t size, size_t nitems, void *userdata) {
    auto *ctx = static_cast<StreamPostCtx *>(userdata);
    size_t total = size * nitems;
    std::string line(buffer, total);
    while (!line.empty() && (line.back() == '\r' || line.back() == '\n')) {
        line.pop_back();
    }
    size_t colon = line.find(':');
    if (colon != std::string::npos && colon > 0) {
        std::string key = line.substr(0, colon);
        size_t vstart = colon + 1;
        while (vstart < line.size() && (line[vstart] == ' ' || line[vstart] == '\t')) ++vstart;
        ctx->headers.emplace_back(std::move(key), line.substr(vstart));
    }
    return total;
}

size_t stream_post_write_cb(char *ptr, size_t size, size_t nmemb, void *userdata) {
    auto *ctx = static_cast<StreamPostCtx *>(userdata);
    size_t total = size * nmemb;
    if (ctx->should_stop && *ctx->should_stop && (*ctx->should_stop)()) {
        ctx->aborted = true;
        return 0;
    }
    if (!ctx->headers_notified) {
        ctx->headers_notified = true;
        curl_easy_getinfo(ctx->curl, CURLINFO_RESPONSE_CODE, &ctx->status);
        if (ctx->status >= 200 && ctx->status < 300) {
            if (ctx->on_headers && *ctx->on_headers && !(*ctx->on_headers)(ctx->status, ctx->headers)) {
                ctx->aborted = true;
                return 0;
            }
        }
    }
    if (ctx->status < 200 || ctx->status >= 300) {
        if (ctx->error_body && ctx->error_body->size() < 65536u) {
            size_t avail = 65536u - ctx->error_body->size();
            ctx->error_body->append(ptr, total < avail ? total : avail);
        }
        return total;
    }
    if (ctx->received + total > ctx->max_bytes) {
        ctx->overflow = true;
        return 0;
    }
    ctx->received += total;
    if (ctx->on_chunk && *ctx->on_chunk && !(*ctx->on_chunk)(ptr, total)) {
        ctx->aborted = true;
        return 0;
    }
    return total;
}

}  // namespace

void HttpClient::global_init() {
    curl_global_init(CURL_GLOBAL_DEFAULT);
}

void HttpClient::global_cleanup() {
    curl_global_cleanup();
}

HttpResponse HttpClient::request(const std::string &method,
                                 const std::string &url,
                                 const std::vector<std::string> &headers,
                                 const std::string &body,
                                 long connect_timeout_ms,
                                 long total_timeout_ms,
                                 const std::function<bool()> &should_stop,
                                 size_t max_body_bytes) {
    HttpResponse resp;
    CURL *curl = curl_easy_init();
    if (!curl) {
        resp.error = "curl_easy_init failed";
        return resp;
    }

    RequestCtx ctx;
    ctx.resp = &resp;
    ctx.max_bytes = max_body_bytes;
    ctx.should_stop = &should_stop;

    struct curl_slist *hdr_list = nullptr;
    for (const auto &h : headers) {
        hdr_list = curl_slist_append(hdr_list, h.c_str());
    }

    curl_easy_setopt(curl, CURLOPT_URL, url.c_str());
    curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);
    curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 0L);
    curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT_MS, connect_timeout_ms);
    curl_easy_setopt(curl, CURLOPT_TIMEOUT_MS, total_timeout_ms);
    curl_easy_setopt(curl, CURLOPT_USERAGENT, "CardputerZero-Rakazo/0.4.0");
    curl_easy_setopt(curl, CURLOPT_HTTPHEADER, hdr_list);
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, write_body_cb);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, &ctx);
    curl_easy_setopt(curl, CURLOPT_HEADERFUNCTION, header_cb);
    curl_easy_setopt(curl, CURLOPT_HEADERDATA, &ctx);
    curl_easy_setopt(curl, CURLOPT_NOPROGRESS, 0L);
    curl_easy_setopt(curl, CURLOPT_XFERINFOFUNCTION, progress_cb);
    curl_easy_setopt(curl, CURLOPT_XFERINFODATA, const_cast<std::function<bool()> *>(&should_stop));

    if (method == "POST") {
        curl_easy_setopt(curl, CURLOPT_POST, 1L);
        curl_easy_setopt(curl, CURLOPT_POSTFIELDS, body.data());
        curl_easy_setopt(curl, CURLOPT_POSTFIELDSIZE_LARGE, static_cast<curl_off_t>(body.size()));
    } else if (method != "GET") {
        curl_easy_setopt(curl, CURLOPT_CUSTOMREQUEST, method.c_str());
        if (!body.empty()) {
            curl_easy_setopt(curl, CURLOPT_POSTFIELDS, body.data());
            curl_easy_setopt(curl, CURLOPT_POSTFIELDSIZE_LARGE, static_cast<curl_off_t>(body.size()));
        }
    }

    CURLcode rc = curl_easy_perform(curl);
    curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &resp.status_code);

    if (ctx.overflow) {
        resp.error = "Response exceeded size limit";
    } else if (resp.cancelled || rc == CURLE_ABORTED_BY_CALLBACK) {
        resp.cancelled = true;
        resp.error = "Cancelled";
    } else if (rc != CURLE_OK) {
        resp.error = curl_easy_strerror(rc);
    }

    if (hdr_list) curl_slist_free_all(hdr_list);
    curl_easy_cleanup(curl);
    return resp;
}

long HttpClient::stream_post(
    const std::string &url,
    const std::vector<std::string> &headers,
    const std::string &body,
    long connect_timeout_ms,
    long total_timeout_ms,
    const std::function<bool(long, const std::vector<std::pair<std::string, std::string>> &)> &on_headers,
    const std::function<bool(const char *, size_t)> &on_chunk,
    const std::function<bool()> &should_stop,
    std::string &out_error_body,
    std::string &out_error,
    size_t max_bytes) {
    out_error_body.clear();
    out_error.clear();
    CURL *curl = curl_easy_init();
    if (!curl) {
        out_error = "curl_easy_init failed";
        return 0;
    }

    StreamPostCtx ctx;
    ctx.curl = curl;
    ctx.error_body = &out_error_body;
    ctx.max_bytes = max_bytes;
    ctx.on_headers = &on_headers;
    ctx.on_chunk = &on_chunk;
    ctx.should_stop = &should_stop;

    struct curl_slist *hdr_list = nullptr;
    for (const auto &h : headers) {
        hdr_list = curl_slist_append(hdr_list, h.c_str());
    }

    curl_easy_setopt(curl, CURLOPT_URL, url.c_str());
    curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);
    curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 0L);
    curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT_MS, connect_timeout_ms);
    curl_easy_setopt(curl, CURLOPT_TIMEOUT_MS, total_timeout_ms);
    curl_easy_setopt(curl, CURLOPT_USERAGENT, "CardputerZero-Rakazo/0.4.0");
    curl_easy_setopt(curl, CURLOPT_HTTPHEADER, hdr_list);
    curl_easy_setopt(curl, CURLOPT_POST, 1L);
    curl_easy_setopt(curl, CURLOPT_POSTFIELDS, body.data());
    curl_easy_setopt(curl, CURLOPT_POSTFIELDSIZE_LARGE, static_cast<curl_off_t>(body.size()));
    curl_easy_setopt(curl, CURLOPT_HEADERFUNCTION, stream_post_header_cb);
    curl_easy_setopt(curl, CURLOPT_HEADERDATA, &ctx);
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, stream_post_write_cb);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, &ctx);
    curl_easy_setopt(curl, CURLOPT_NOPROGRESS, 0L);
    curl_easy_setopt(curl, CURLOPT_XFERINFOFUNCTION, progress_cb);
    curl_easy_setopt(curl, CURLOPT_XFERINFODATA, const_cast<std::function<bool()> *>(&should_stop));

    CURLcode rc = curl_easy_perform(curl);
    long status = 0;
    curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &status);

    if (ctx.overflow) {
        out_error = "Audio response exceeded size limit";
    } else if (rc != CURLE_OK && !ctx.aborted && rc != CURLE_ABORTED_BY_CALLBACK) {
        out_error = curl_easy_strerror(rc);
    }

    if (hdr_list) curl_slist_free_all(hdr_list);
    curl_easy_cleanup(curl);
    return status;
}

long HttpClient::stream_sse(const std::string &url,
                            const std::vector<std::string> &headers,
                            const std::string &body,
                            const std::function<bool(const char *, size_t)> &on_chunk,
                            const std::function<bool()> &should_stop,
                            std::string &out_error) {
    out_error.clear();
    CURL *curl = curl_easy_init();
    if (!curl) {
        out_error = "curl_easy_init failed";
        return 0;
    }

    SseCtx ctx;
    ctx.on_chunk = &on_chunk;
    ctx.should_stop = &should_stop;

    struct curl_slist *hdr_list = nullptr;
    for (const auto &h : headers) {
        hdr_list = curl_slist_append(hdr_list, h.c_str());
    }
    hdr_list = curl_slist_append(hdr_list, "Accept: text/event-stream");
    hdr_list = curl_slist_append(hdr_list, "Cache-Control: no-cache");

    curl_easy_setopt(curl, CURLOPT_URL, url.c_str());
    curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);
    curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 0L);
    curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT_MS, 8000L);
    curl_easy_setopt(curl, CURLOPT_LOW_SPEED_LIMIT, 1L);
    curl_easy_setopt(curl, CURLOPT_LOW_SPEED_TIME, 50L);
    curl_easy_setopt(curl, CURLOPT_TCP_KEEPALIVE, 1L);
    curl_easy_setopt(curl, CURLOPT_USERAGENT, "CardputerZero-Rakazo/0.4.0");
    curl_easy_setopt(curl, CURLOPT_HTTPHEADER, hdr_list);
    curl_easy_setopt(curl, CURLOPT_POST, 1L);
    curl_easy_setopt(curl, CURLOPT_POSTFIELDS, body.data());
    curl_easy_setopt(curl, CURLOPT_POSTFIELDSIZE_LARGE, static_cast<curl_off_t>(body.size()));
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, sse_write_cb);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, &ctx);
    curl_easy_setopt(curl, CURLOPT_NOPROGRESS, 0L);
    curl_easy_setopt(curl, CURLOPT_XFERINFOFUNCTION, progress_cb);
    curl_easy_setopt(curl, CURLOPT_XFERINFODATA, const_cast<std::function<bool()> *>(&should_stop));

    CURLcode rc = curl_easy_perform(curl);
    long status = 0;
    curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &status);

    if (rc != CURLE_OK && !ctx.aborted && rc != CURLE_ABORTED_BY_CALLBACK) {
        out_error = curl_easy_strerror(rc);
    }

    if (hdr_list) curl_slist_free_all(hdr_list);
    curl_easy_cleanup(curl);
    return status;
}

}  // namespace rakazo
