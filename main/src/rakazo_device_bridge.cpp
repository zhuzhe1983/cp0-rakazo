#include "rakazo_device_bridge.h"

#include "rakazo_http.h"
#include "rakazo_kandao_skill.h"
#include "rakazo_protocol.h"

#include <curl/curl.h>
#include <dirent.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <deque>
#include <filesystem>
#include <fstream>
#include <random>
#include <sstream>
#include <vector>

#include <nlohmann/json.hpp>

namespace rakazo {
namespace {

namespace fs = std::filesystem;

constexpr const char *kPairPath = "/api/devices/pair";
constexpr const char *kConnectPath = "/api/devices/connect";
constexpr const char *kSelfPath = "/api/devices/self";
constexpr const char *kRevokedHeader = "x-rakazo-device-revoked";
constexpr size_t kHostComputerMaxBytes = 12u * 1024u * 1024u;
constexpr size_t kMaxWsMessageBytes = kHostComputerMaxBytes + 4096u;
constexpr int kPingIntervalSec = 30;
constexpr int kHeartbeatIntervalSec = 30;
constexpr int kDefaultCmdTimeoutMs = 120000;
constexpr int kMaxCmdTimeoutMs = 600000;
constexpr size_t kMaxActiveCalls = 16;

// --- Minimal RFC 3174 SHA-1 (for Sec-WebSocket-Accept) ---
std::array<uint8_t, 20> sha1_bytes(const std::string &input) {
    uint32_t h0 = 0x67452301u, h1 = 0xEFCDAB89u, h2 = 0x98BADCFEu, h3 = 0x10325476u, h4 = 0xC3D2E1F0u;
    std::vector<uint8_t> msg(input.begin(), input.end());
    uint64_t bit_len = static_cast<uint64_t>(msg.size()) * 8u;
    msg.push_back(0x80u);
    while ((msg.size() % 64u) != 56u) msg.push_back(0u);
    for (int i = 7; i >= 0; --i) msg.push_back(static_cast<uint8_t>((bit_len >> (i * 8)) & 0xFFu));

    auto rol = [](uint32_t v, int bits) -> uint32_t { return (v << bits) | (v >> (32 - bits)); };
    for (size_t off = 0; off < msg.size(); off += 64u) {
        uint32_t w[80];
        for (int i = 0; i < 16; ++i) {
            w[i] = (static_cast<uint32_t>(msg[off + i * 4]) << 24) |
                   (static_cast<uint32_t>(msg[off + i * 4 + 1]) << 16) |
                   (static_cast<uint32_t>(msg[off + i * 4 + 2]) << 8) |
                   static_cast<uint32_t>(msg[off + i * 4 + 3]);
        }
        for (int i = 16; i < 80; ++i) w[i] = rol(w[i - 3] ^ w[i - 8] ^ w[i - 14] ^ w[i - 16], 1);
        uint32_t a = h0, b = h1, c = h2, d = h3, e = h4;
        for (int i = 0; i < 80; ++i) {
            uint32_t f = 0, k = 0;
            if (i < 20) { f = (b & c) | ((~b) & d); k = 0x5A827999u; }
            else if (i < 40) { f = b ^ c ^ d; k = 0x6ED9EBA1u; }
            else if (i < 60) { f = (b & c) | (b & d) | (c & d); k = 0x8F1BBCDCu; }
            else { f = b ^ c ^ d; k = 0xCA62C1D6u; }
            uint32_t tmp = rol(a, 5) + f + e + k + w[i];
            e = d; d = c; c = rol(b, 30); b = a; a = tmp;
        }
        h0 += a; h1 += b; h2 += c; h3 += d; h4 += e;
    }
    std::array<uint8_t, 20> out{};
    uint32_t hs[5] = {h0, h1, h2, h3, h4};
    for (int i = 0; i < 5; ++i) {
        out[i * 4 + 0] = static_cast<uint8_t>((hs[i] >> 24) & 0xFFu);
        out[i * 4 + 1] = static_cast<uint8_t>((hs[i] >> 16) & 0xFFu);
        out[i * 4 + 2] = static_cast<uint8_t>((hs[i] >> 8) & 0xFFu);
        out[i * 4 + 3] = static_cast<uint8_t>(hs[i] & 0xFFu);
    }
    return out;
}

// --- Minimal FIPS 180-4 SHA-256 (for botId workspace key) ---
std::string sha256_hex(const std::string &input) {
    static const uint32_t k[64] = {
        0x428a2f98u, 0x71374491u, 0xb5c0fbcfu, 0xe9b5dba5u, 0x3956c25bu, 0x59f111f1u, 0x923f82a4u, 0xab1c5ed5u,
        0xd807aa98u, 0x12835b01u, 0x243185beu, 0x550c7dc3u, 0x72be5d74u, 0x80deb1feu, 0x9bdc06a7u, 0xc19bf174u,
        0xe49b69c1u, 0xefbe4786u, 0x0fc19dc6u, 0x240ca1ccu, 0x2de92c6fu, 0x4a7484aau, 0x5cb0a9dcu, 0x76f988dau,
        0x983e5152u, 0xa831c66du, 0xb00327c8u, 0xbf597fc7u, 0xc6e00bf3u, 0xd5a79147u, 0x06ca6351u, 0x14292967u,
        0x27b70a85u, 0x2e1b2138u, 0x4d2c6dfcu, 0x53380d13u, 0x650a7354u, 0x766a0abbu, 0x81c2c92eu, 0x92722c85u,
        0xa2bfe8a1u, 0xa81a664bu, 0xc24b8b70u, 0xc76c51a3u, 0xd192e819u, 0xd6990624u, 0xf40e3585u, 0x106aa070u,
        0x19a4c116u, 0x1e376c08u, 0x2748774cu, 0x34b0bcb5u, 0x391c0cb3u, 0x4ed8aa4au, 0x5b9cca4fu, 0x682e6ff3u,
        0x748f82eeu, 0x78a5636fu, 0x84c87814u, 0x8cc70208u, 0x90befffau, 0xa4506cebu, 0xbef9a3f7u, 0xc67178f2u,
    };
    uint32_t h[8] = {
        0x6a09e667u, 0xbb67ae85u, 0x3c6ef372u, 0xa54ff53au,
        0x510e527fu, 0x9b05688cu, 0x1f83d9abu, 0x5be0cd19u,
    };
    std::vector<uint8_t> msg(input.begin(), input.end());
    uint64_t bit_len = static_cast<uint64_t>(msg.size()) * 8u;
    msg.push_back(0x80u);
    while ((msg.size() % 64u) != 56u) msg.push_back(0u);
    for (int i = 7; i >= 0; --i) msg.push_back(static_cast<uint8_t>((bit_len >> (i * 8)) & 0xFFu));

    auto ror = [](uint32_t v, int bits) -> uint32_t { return (v >> bits) | (v << (32 - bits)); };
    for (size_t off = 0; off < msg.size(); off += 64u) {
        uint32_t w[64];
        for (int i = 0; i < 16; ++i) {
            w[i] = (static_cast<uint32_t>(msg[off + i * 4]) << 24) |
                   (static_cast<uint32_t>(msg[off + i * 4 + 1]) << 16) |
                   (static_cast<uint32_t>(msg[off + i * 4 + 2]) << 8) |
                   static_cast<uint32_t>(msg[off + i * 4 + 3]);
        }
        for (int i = 16; i < 64; ++i) {
            uint32_t s0 = ror(w[i - 15], 7) ^ ror(w[i - 15], 18) ^ (w[i - 15] >> 3);
            uint32_t s1 = ror(w[i - 2], 17) ^ ror(w[i - 2], 19) ^ (w[i - 2] >> 10);
            w[i] = w[i - 16] + s0 + w[i - 7] + s1;
        }
        uint32_t a = h[0], b = h[1], c = h[2], d = h[3], e = h[4], f = h[5], g = h[6], hh = h[7];
        for (int i = 0; i < 64; ++i) {
            uint32_t S1 = ror(e, 6) ^ ror(e, 11) ^ ror(e, 25);
            uint32_t ch = (e & f) ^ ((~e) & g);
            uint32_t t1 = hh + S1 + ch + k[i] + w[i];
            uint32_t S0 = ror(a, 2) ^ ror(a, 13) ^ ror(a, 22);
            uint32_t maj = (a & b) ^ (a & c) ^ (b & c);
            uint32_t t2 = S0 + maj;
            hh = g; g = f; f = e; e = d + t1; d = c; c = b; b = a; a = t1 + t2;
        }
        h[0] += a; h[1] += b; h[2] += c; h[3] += d;
        h[4] += e; h[5] += f; h[6] += g; h[7] += hh;
    }
    char hex[65];
    for (int i = 0; i < 8; ++i) std::snprintf(hex + i * 8, 9, "%08x", h[i]);
    return std::string(hex, 64);
}

void random_bytes(uint8_t *dst, size_t n) {
    std::ifstream urandom("/dev/urandom", std::ios::binary);
    if (urandom.good()) {
        urandom.read(reinterpret_cast<char *>(dst), static_cast<std::streamsize>(n));
        if (urandom.gcount() == static_cast<std::streamsize>(n)) return;
    }
    std::random_device rd;
    for (size_t i = 0; i < n; ++i) dst[i] = static_cast<uint8_t>(rd() & 0xFFu);
}

std::string random_hex(size_t num_bytes) {
    std::vector<uint8_t> raw(num_bytes);
    random_bytes(raw.data(), raw.size());
    std::string out;
    out.resize(num_bytes * 2u);
    static const char kHex[] = "0123456789abcdef";
    for (size_t i = 0; i < num_bytes; ++i) {
        out[i * 2u] = kHex[(raw[i] >> 4) & 0xFu];
        out[i * 2u + 1u] = kHex[raw[i] & 0xFu];
    }
    return out;
}

const char *host_platform() {
#if defined(__APPLE__)
    return "darwin";
#else
    return "linux";
#endif
}

std::string user_home_dir() {
    const char *h = std::getenv("HOME");
    if (h && h[0]) {
        std::error_code ec;
        auto p = fs::weakly_canonical(fs::path(h), ec);
        return ec ? std::string(h) : p.string();
    }
    return "/tmp";
}

std::string to_lower_copy(std::string s) {
    for (char &ch : s) ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
    return s;
}

std::string iso_utc_now() {
    std::time_t t = std::time(nullptr);
    std::tm gm{};
    gmtime_r(&t, &gm);
    char buf[32];
    std::strftime(buf, sizeof(buf), "%Y-%m-%dT%H:%M:%SZ", &gm);
    return buf;
}

bool is_path_within(const fs::path &candidate, const fs::path &root) {
    auto ci = candidate.begin();
    auto ri = root.begin();
    for (; ri != root.end(); ++ri, ++ci) {
        if (ci == candidate.end() || *ci != *ri) return false;
    }
    return true;
}

bool normalize_rel_path(const std::string &raw, std::string &out_rel) {
    out_rel.clear();
    std::string s = raw;
    for (char &c : s) {
        if (c == '\0') return false;
        if (c == '\\') c = '/';
    }
    size_t i = 0;
    while (i < s.size() && (s[i] == '/' || s[i] == ' ')) ++i;
    std::vector<std::string> parts;
    while (i < s.size()) {
        size_t next = s.find('/', i);
        std::string part = (next == std::string::npos) ? s.substr(i) : s.substr(i, next - i);
        if (part == "..") return false;
        if (!part.empty() && part != ".") parts.push_back(std::move(part));
        if (next == std::string::npos) break;
        i = next + 1;
    }
    for (size_t k = 0; k < parts.size(); ++k) {
        if (k > 0) out_rel.push_back('/');
        out_rel += parts[k];
    }
    return true;
}

bool resolve_workspace_target(const fs::path &home,
                              const std::string &rel_raw,
                              bool must_exist,
                              fs::path &out_target,
                              std::string &out_err) {
    std::string rel;
    if (!normalize_rel_path(rel_raw, rel)) {
        out_err = "Path escapes the computer workspace";
        return false;
    }
    std::error_code ec;
    fs::path resolved_home = fs::canonical(home, ec);
    if (ec) {
        out_err = "computer file not found";
        return false;
    }
    fs::path cand = rel.empty() ? resolved_home : (resolved_home / rel);
    if (must_exist) {
        if (!fs::exists(cand, ec)) {
            out_err = "computer file not found";
            return false;
        }
        fs::path resolved = fs::canonical(cand, ec);
        if (ec || !is_path_within(resolved, resolved_home)) {
            out_err = "Path escapes the computer workspace";
            return false;
        }
        out_target = resolved;
        return true;
    }
    fs::path parent = cand.parent_path();
    fs::create_directories(parent, ec);
    if (ec) {
        out_err = "Local computer operation failed";
        return false;
    }
    fs::path resolved_parent = fs::canonical(parent, ec);
    if (ec || !is_path_within(resolved_parent, resolved_home)) {
        out_err = "Path escapes the computer workspace";
        return false;
    }
    fs::path target = resolved_parent / cand.filename();
    if (fs::is_symlink(target, ec)) {
        out_err = "Path escapes the computer workspace";
        return false;
    }
    out_target = target;
    return true;
}

void kill_pid_group(pid_t pid) {
    if (pid <= 0) return;
    kill(-pid, SIGTERM);
    for (int i = 0; i < 10; ++i) {
        int st = 0;
        if (waitpid(pid, &st, WNOHANG) == pid) return;
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }
    kill(-pid, SIGKILL);
    int st = 0;
    waitpid(pid, &st, 0);
}

// Build masked RFC 6455 client frame
std::string build_ws_frame(uint8_t opcode, const uint8_t *payload, size_t len) {
    uint8_t mask[4];
    random_bytes(mask, 4);
    std::string out;
    out.reserve(14 + len);
    out.push_back(static_cast<char>(0x80u | (opcode & 0x0Fu)));
    if (len < 126u) {
        out.push_back(static_cast<char>(0x80u | len));
    } else if (len < 65536u) {
        out.push_back(static_cast<char>(0x80u | 126u));
        out.push_back(static_cast<char>((len >> 8) & 0xFFu));
        out.push_back(static_cast<char>(len & 0xFFu));
    } else {
        out.push_back(static_cast<char>(0x80u | 127u));
        uint64_t l64 = static_cast<uint64_t>(len);
        for (int i = 7; i >= 0; --i) out.push_back(static_cast<char>((l64 >> (i * 8)) & 0xFFu));
    }
    out.append(reinterpret_cast<const char *>(mask), 4);
    for (size_t i = 0; i < len; ++i) {
        out.push_back(static_cast<char>(payload[i] ^ mask[i & 3u]));
    }
    return out;
}

bool curl_send_all(CURL *curl, curl_socket_t sockfd, const char *data, size_t len,
                   const std::function<bool()> &should_stop) {
    size_t sent_total = 0;
    auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(15);
    while (sent_total < len) {
        if (should_stop() || std::chrono::steady_clock::now() > deadline) return false;
        size_t n = 0;
        CURLcode rc = curl_easy_send(curl, data + sent_total, len - sent_total, &n);
        if (rc == CURLE_OK) {
            sent_total += n;
            continue;
        }
        if (rc == CURLE_AGAIN) {
            struct pollfd pfd{};
            pfd.fd = sockfd;
            pfd.events = POLLOUT;
            poll(&pfd, 1, 100);
            continue;
        }
        return false;
    }
    return true;
}

bool parse_url_host_header(const std::string &server_url, std::string &out_host_hdr) {
    size_t sep = server_url.find("://");
    if (sep == std::string::npos) return false;
    std::string rest = server_url.substr(sep + 3);
    while (!rest.empty() && rest.back() == '/') rest.pop_back();
    size_t slash = rest.find('/');
    out_host_hdr = (slash == std::string::npos) ? rest : rest.substr(0, slash);
    return !out_host_hdr.empty();
}

}  // namespace

std::string UserDeviceBridge::default_device_name() {
    char host[128] = {0};
    if (gethostname(host, sizeof(host) - 1) == 0 && host[0] != '\0') {
        std::string s(host);
        if (s != "localhost" && s != "localhost.localdomain") {
            if (s.size() > 120) s.resize(120);
            return s;
        }
    }
    return "CardputerZero";
}

bool UserDeviceBridge::is_secure_device_origin(const std::string &server_url) {
    if (server_url.rfind("https://", 0) == 0 && server_url.size() > 8) return true;
    if (server_url.rfind("http://", 0) == 0) {
        std::string rest = server_url.substr(7);
        size_t end = rest.find_first_of(":/");
        std::string host = to_lower_copy(end == std::string::npos ? rest : rest.substr(0, end));
        return host == "127.0.0.1" || host == "localhost" || host == "[::1]";
    }
    return false;
}

UserDeviceBridge::UserDeviceBridge(std::string computer_root,
                                   size_t max_file_bytes,
                                   StatusCallback on_status,
                                   PairedCallback on_paired,
                                   ClearedCallback on_cleared)
    : computer_root_(std::move(computer_root)),
      max_file_bytes_(max_file_bytes),
      on_status_(std::move(on_status)),
      on_paired_(std::move(on_paired)),
      on_cleared_(std::move(on_cleared)),
      device_name_(default_device_name()) {
    if (pipe(wake_pipe_) == 0) {
        fcntl(wake_pipe_[0], F_SETFL, O_NONBLOCK);
        fcntl(wake_pipe_[1], F_SETFL, O_NONBLOCK);
    }
}

UserDeviceBridge::~UserDeviceBridge() {
    shutdown();
    if (wake_pipe_[0] >= 0) close(wake_pipe_[0]);
    if (wake_pipe_[1] >= 0) close(wake_pipe_[1]);
}

void UserDeviceBridge::wake_io() {
    if (wake_pipe_[1] >= 0) {
        char b = 1;
        ssize_t r = write(wake_pipe_[1], &b, 1);
        (void)r;
    }
}

void UserDeviceBridge::start() {
    ensure_shared_kandao_skill();
    std::lock_guard<std::mutex> lk(mutex_);
    if (started_) return;
    stop_.store(false);
    started_ = true;
    thread_ = std::thread(&UserDeviceBridge::loop, this);
}

void UserDeviceBridge::cancel_all_calls_locked() {
    for (auto &kv : active_calls_) {
        kv.second->cancelled.store(true);
        pid_t p = kv.second->pid.load();
        if (p > 0) kill(-p, SIGTERM);
    }
    active_calls_.clear();
}

void UserDeviceBridge::shutdown() {
    {
        std::lock_guard<std::mutex> lk(mutex_);
        if (!started_) return;
        stop_.store(true);
        enabled_ = false;
        epoch_.fetch_add(1);
        cancel_all_calls_locked();
        started_ = false;
    }
    wake_io();
    cv_.notify_all();
    if (thread_.joinable()) thread_.join();
}

void UserDeviceBridge::configure(bool enabled,
                                 const std::string &server_url,
                                 const std::string &session_token,
                                 const std::string &user_id,
                                 const std::string &device_id,
                                 const std::string &device_token,
                                 const std::string &device_name,
                                 bool force_reconnect) {
    bool notify_disabled = false;
    {
        std::lock_guard<std::mutex> lk(mutex_);
        std::string norm_name = device_name.empty() ? default_device_name() : device_name;
        if (norm_name.size() > 120) norm_name.resize(120);
        bool changed = force_reconnect || enabled_ != enabled || server_url_ != server_url ||
                       session_token_ != session_token || user_id_ != user_id ||
                       (!device_token.empty() && device_token_ != device_token);
        enabled_ = enabled;
        server_url_ = server_url;
        session_token_ = session_token;
        user_id_ = user_id;
        device_name_ = norm_name;
        if (!device_id.empty() && !device_token.empty()) {
            device_id_ = device_id;
            device_token_ = device_token;
        }
        if (changed) {
            epoch_.fetch_add(1);
            cancel_all_calls_locked();
        }
        if (!enabled_) notify_disabled = true;
    }
    if (notify_disabled) emit_status("disabled", false, "");
    wake_io();
    cv_.notify_all();
}

void UserDeviceBridge::revoke_and_disable(const std::string &server_url, const std::string &device_token) {
    configure(false, server_url, "", "", "", "", device_name_, true);
    {
        std::lock_guard<std::mutex> lk(mutex_);
        device_id_.clear();
        secure_wipe(device_token_);
    }
    if (!server_url.empty() && !device_token.empty() && is_secure_device_origin(server_url)) {
        std::vector<std::string> hdrs = {"Authorization: Bearer " + device_token};
        HttpClient::request("DELETE", server_url + kSelfPath, hdrs, "", 5000, 8000,
                            [this]() { return stop_.load(); }, 65536u);
    }
    if (on_cleared_) on_cleared_();
}

void UserDeviceBridge::emit_status(const std::string &state, bool connected, const std::string &error) {
    DeviceBridgeStatus st;
    {
        std::lock_guard<std::mutex> lk(mutex_);
        st.state = state;
        st.connected = connected;
        st.active_jobs = static_cast<int>(active_calls_.size());
        st.device_id = device_id_;
        st.device_name = device_name_;
        st.error = error;
    }
    if (on_status_) on_status_(st);
}

bool UserDeviceBridge::pair_device(const std::string &server_url,
                                   const std::string &session_token,
                                   const std::string &device_name,
                                   std::string &out_dev_id,
                                   std::string &out_user_id,
                                   std::string &out_dev_token,
                                   std::string &out_err) {
    nlohmann::json body = {
        {"name", device_name},
        {"platform", host_platform()},
        {"pairingKey", random_hex(32)},
    };
    // Omit Origin header just like Rakazo Desktop main process.
    std::vector<std::string> hdrs = {
        "Content-Type: application/json",
        "Authorization: Bearer " + session_token,
    };
    HttpResponse res = HttpClient::request(
        "POST", server_url + kPairPath, hdrs, body.dump(),
        8000, 15000, [this]() { return stop_.load(); }, 256u * 1024u);
    if (!res.error.empty() || (res.status_code != 200 && res.status_code != 201)) {
        out_err = res.error.empty() ? ("HTTP " + std::to_string(res.status_code)) : res.error;
        try {
            auto j = nlohmann::json::parse(res.body);
            if (j.is_object() && j.contains("error") && j["error"].is_string()) {
                out_err = j["error"].get<std::string>();
            }
        } catch (...) {
        }
        return false;
    }
    try {
        auto j = nlohmann::json::parse(res.body);
        out_dev_id = j.value("deviceId", "");
        out_user_id = j.value("userId", "");
        out_dev_token = j.value("token", "");
        if (out_dev_id.empty() || out_dev_token.empty()) {
            out_err = "Invalid pairing response";
            return false;
        }
        return true;
    } catch (...) {
        out_err = "Pairing JSON parse error";
        return false;
    }
}

void UserDeviceBridge::loop() {
    int attempt = 0;
    std::mt19937 rng(static_cast<unsigned int>(std::time(nullptr)));

    while (!stop_.load()) {
        bool enabled = false;
        std::string server_url, session_token, user_id, dev_id, dev_token, dev_name;
        uint64_t my_epoch = 0;
        {
            std::unique_lock<std::mutex> lk(mutex_);
            cv_.wait_for(lk, std::chrono::milliseconds(400), [this]() {
                return stop_.load() || (enabled_ && !server_url_.empty() && !session_token_.empty());
            });
            if (stop_.load()) break;
            enabled = enabled_;
            server_url = server_url_;
            session_token = session_token_;
            user_id = user_id_;
            dev_id = device_id_;
            dev_token = device_token_;
            dev_name = device_name_;
            my_epoch = epoch_.load();
        }
        if (!enabled || server_url.empty() || session_token.empty()) {
            attempt = 0;
            continue;
        }
        if (!is_secure_device_origin(server_url)) {
            emit_status("error", false, "HTTPS or loopback required");
            std::unique_lock<std::mutex> lk(mutex_);
            cv_.wait_for(lk, std::chrono::seconds(5), [this, my_epoch]() {
                return stop_.load() || epoch_.load() != my_epoch;
            });
            continue;
        }

        auto is_stale = [this, my_epoch]() {
            return stop_.load() || epoch_.load() != my_epoch;
        };

        // 1. Pair device if we don't have a saved token
        if (dev_token.empty()) {
            emit_status("pairing", false, "");
            std::string new_id, new_uid, new_tok, perr;
            if (!pair_device(server_url, session_token, dev_name, new_id, new_uid, new_tok, perr)) {
                if (is_stale()) continue;
                emit_status("error", false, "Pair: " + perr);
                int ceiling = std::min(60, 1 << std::min(attempt, 6));
                int wait_ms = 500 + static_cast<int>(rng() % static_cast<unsigned>(ceiling * 1000));
                attempt++;
                std::unique_lock<std::mutex> lk(mutex_);
                cv_.wait_for(lk, std::chrono::milliseconds(wait_ms), is_stale);
                continue;
            }
            if (is_stale()) continue;
            {
                std::lock_guard<std::mutex> lk(mutex_);
                if (epoch_.load() != my_epoch) continue;
                device_id_ = new_id;
                device_token_ = new_tok;
                dev_id = new_id;
                dev_token = new_tok;
            }
            if (on_paired_) on_paired_(new_id, new_tok, new_uid.empty() ? user_id : new_uid, server_url, dev_name);
        }

        // 2. Connect TCP (+ TLS for https://) via libcurl CONNECT_ONLY (HTTP/1.1 ALPN)
        emit_status("connecting", false, "");
        std::string host_hdr;
        if (!parse_url_host_header(server_url, host_hdr)) {
            emit_status("error", false, "Invalid server URL");
            break;
        }

        CURL *curl = curl_easy_init();
        if (!curl) {
            emit_status("error", false, "curl_easy_init failed");
            std::this_thread::sleep_for(std::chrono::seconds(2));
            continue;
        }

        curl_easy_setopt(curl, CURLOPT_URL, server_url.c_str());
        curl_easy_setopt(curl, CURLOPT_CONNECT_ONLY, 1L);
        curl_easy_setopt(curl, CURLOPT_HTTP_VERSION, CURL_HTTP_VERSION_1_1);
        curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);
        curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT_MS, 15000L);
        curl_easy_setopt(curl, CURLOPT_TCP_KEEPALIVE, 1L);

        CURLcode crc = curl_easy_perform(curl);
        curl_socket_t sockfd = CURL_SOCKET_BAD;
        if (crc == CURLE_OK) {
            curl_easy_getinfo(curl, CURLINFO_ACTIVESOCKET, &sockfd);
        }

        bool token_revoked = false;
        auto opened_at = std::chrono::steady_clock::time_point{};
        bool was_open = false;

        if (crc != CURLE_OK || sockfd == CURL_SOCKET_BAD) {
            if (!is_stale()) emit_status("error", false, std::string("WS connect: ") + curl_easy_strerror(crc));
        } else {
            // 3. RFC 6455 HTTP/1.1 WebSocket Upgrade handshake
            uint8_t key_raw[16];
            random_bytes(key_raw, sizeof(key_raw));
            std::string ws_key = base64_encode(key_raw, sizeof(key_raw));

            std::ostringstream req;
            req << "GET " << kConnectPath << " HTTP/1.1\r\n"
                << "Host: " << host_hdr << "\r\n"
                << "Upgrade: websocket\r\n"
                << "Connection: Upgrade\r\n"
                << "Sec-WebSocket-Key: " << ws_key << "\r\n"
                << "Sec-WebSocket-Version: 13\r\n"
                << "Authorization: Bearer " << dev_token << "\r\n"
                << "User-Agent: CardputerZero-Rakazo/0.3.0\r\n\r\n";
            std::string req_str = req.str();

            std::string rx_buf;
            bool handshake_ok = false;
            int http_status = 0;
            std::string revoked_reason;

            if (curl_send_all(curl, sockfd, req_str.data(), req_str.size(), is_stale)) {
                auto hs_deadline = std::chrono::steady_clock::now() + std::chrono::seconds(15);
                size_t sep = std::string::npos;
                while (!is_stale() && std::chrono::steady_clock::now() < hs_deadline) {
                    char tmp[4096];
                    size_t n = 0;
                    CURLcode rrc = curl_easy_recv(curl, tmp, sizeof(tmp), &n);
                    if (rrc == CURLE_OK && n > 0) {
                        rx_buf.append(tmp, n);
                        sep = rx_buf.find("\r\n\r\n");
                        if (sep != std::string::npos || rx_buf.size() > 65536u) break;
                        continue;
                    }
                    if (rrc == CURLE_AGAIN) {
                        struct pollfd pfds[2] = {
                            {sockfd, POLLIN, 0},
                            {wake_pipe_[0], POLLIN, 0},
                        };
                        poll(pfds, wake_pipe_[0] >= 0 ? 2 : 1, 100);
                        continue;
                    }
                    break;
                }
                if (sep != std::string::npos) {
                    std::string hdrs_str = rx_buf.substr(0, sep);
                    rx_buf.erase(0, sep + 4);
                    std::istringstream hss(hdrs_str);
                    std::string line;
                    if (std::getline(hss, line)) {
                        std::sscanf(line.c_str(), "HTTP/%*s %d", &http_status);
                    }
                    std::string accept_hdr;
                    while (std::getline(hss, line)) {
                        if (!line.empty() && line.back() == '\r') line.pop_back();
                        size_t c = line.find(':');
                        if (c == std::string::npos) continue;
                        std::string k = to_lower_copy(line.substr(0, c));
                        std::string v = line.substr(c + 1);
                        while (!v.empty() && (v.front() == ' ' || v.front() == '\t')) v.erase(v.begin());
                        if (k == "sec-websocket-accept") accept_hdr = v;
                        else if (k == kRevokedHeader) revoked_reason = v;
                    }
                    if (http_status == 101) {
                        auto digest = sha1_bytes(ws_key + "258EAFA5-E914-47DA-95CA-C5AB0DC85B11");
                        std::string expected = base64_encode(digest.data(), digest.size());
                        handshake_ok = (accept_hdr == expected);
                    } else if (http_status == 401) {
                        token_revoked = true;
                    }
                }
            }

            if (token_revoked) {
                {
                    std::lock_guard<std::mutex> lk(mutex_);
                    device_id_.clear();
                    secure_wipe(device_token_);
                }
                if (on_cleared_) on_cleared_();
                emit_status("pairing", false, revoked_reason == "session-ended" ? "Re-pairing..." : "Device revoked");
            } else if (!handshake_ok) {
                if (!is_stale()) {
                    emit_status("error", false,
                                http_status ? ("WS HTTP " + std::to_string(http_status)) : "WS handshake failed");
                }
            } else {
                // 4. Connected! Serve frames on single I/O loop with thread-safe outbox
                was_open = true;
                opened_at = std::chrono::steady_clock::now();
                emit_status("connected", true, "");

                struct Outbox {
                    std::mutex mtx;
                    std::deque<std::string> frames;
                    bool closed = false;
                };
                auto outbox = std::make_shared<Outbox>();

                auto push_out = [this, outbox](std::string raw_ws_frame) {
                    {
                        std::lock_guard<std::mutex> lk(outbox->mtx);
                        if (outbox->closed) return;
                        outbox->frames.push_back(std::move(raw_ws_frame));
                    }
                    wake_io();
                };

                auto send_json_frame = [push_out](const std::string &req_id, const nlohmann::json &frame) {
                    nlohmann::json env = {{"type", "frame"}, {"id", req_id}, {"frame", frame}};
                    std::string body = env.dump();
                    if (body.size() > kMaxWsMessageBytes) {
                        nlohmann::json err_env = {
                            {"type", "frame"},
                            {"id", req_id},
                            {"frame", {{"error", "Local computer response is too large"}}},
                        };
                        body = err_env.dump();
                    }
                    push_out(build_ws_frame(0x1u, reinterpret_cast<const uint8_t *>(body.data()), body.size()));
                };

                auto dispatch_request = [this, send_json_frame, my_epoch](
                                            const std::string &req_id,
                                            const nlohmann::json &req,
                                            const std::shared_ptr<ActiveCall> &call) {
                    bool settled = false;
                    auto emit = [&](const nlohmann::json &frame) {
                        if (settled || call->cancelled.load() || stop_.load() || epoch_.load() != my_epoch) return;
                        if (frame.contains("done") || frame.contains("error")) settled = true;
                        send_json_frame(req_id, frame);
                    };

                    std::string method = req.value("method", "");
                    std::string bot_id = req.value("botId", "");
                    if (method.empty() || bot_id.empty()) {
                        emit({{"error", "Local computer request is invalid"}});
                        return;
                    }

                    std::string key = sha256_hex(bot_id);
                    std::error_code ec;
                    fs::path root_p = fs::weakly_canonical(fs::path(computer_root_), ec);
                    if (ec) root_p = fs::path(computer_root_);
                    fs::path home = root_p / "desktop-computers" / key;
                    fs::path stopped_marker(home.string() + ".stopped");
                    auto is_running = [&]() {
                        std::error_code iec;
                        return fs::is_directory(home, iec) && !fs::exists(stopped_marker, iec);
                    };

                    if (method == "screenObserve" || method == "screenAct") {
                        emit({{"error", "Screen control is not available on this computer."}});
                    } else if (method == "environment") {
                        const char *sh = std::getenv("SHELL");
                        emit({{"value", {
                                  {"platform", host_platform()},
                                  {"home", user_home_dir()},
                                  {"shell", (sh && sh[0]) ? sh : "/bin/sh"},
                              }}});
                        emit({{"done", true}});
                    } else if (method == "provision") {
                        fs::remove(stopped_marker, ec);
                        bool fresh = !fs::is_directory(home, ec);
                        fs::create_directories(home, ec);
                        provision_local_kandao_skill(home.string());
                        emit({{"value", {
                                  {"id", "desktop-" + key},
                                  {"botId", bot_id},
                                  {"kind", "desktop"},
                                  {"providerRef", "host:" + key},
                                  {"fresh", fresh},
                              }}});
                        emit({{"done", true}});
                    } else if (method == "isRunning") {
                        emit({{"value", is_running()}});
                        emit({{"done", true}});
                    } else if (method == "prepare") {
                        provision_local_kandao_skill(home.string());
                        emit({{"value", nullptr}});
                        emit({{"done", true}});
                    } else if (method == "snapshot") {
                        emit({{"value", {
                                  {"id", "desktop-snap-desktop-" + key},
                                  {"createdAt", iso_utc_now()},
                              }}});
                        emit({{"done", true}});
                    } else if (method == "cancelRunWork") {
                        std::string target_run = req.value("targetRunId", "");
                        if (!target_run.empty()) {
                            std::lock_guard<std::mutex> lk(mutex_);
                            for (auto &kv : active_calls_) {
                                if (kv.second->bot_id == bot_id && kv.second->run_id == target_run) {
                                    kv.second->cancelled.store(true);
                                    pid_t p = kv.second->pid.load();
                                    if (p > 0) kill(-p, SIGTERM);
                                }
                            }
                        }
                        emit({{"value", nullptr}});
                        emit({{"done", true}});
                    } else if (method == "stop" || method == "destroy") {
                        {
                            std::lock_guard<std::mutex> lk(mutex_);
                            for (auto &kv : active_calls_) {
                                if (kv.second.get() != call.get() && kv.second->bot_id == bot_id) {
                                    kv.second->cancelled.store(true);
                                    pid_t p = kv.second->pid.load();
                                    if (p > 0) kill(-p, SIGTERM);
                                }
                            }
                        }
                        if (fs::is_directory(home.parent_path(), ec)) {
                            std::ofstream ofs(stopped_marker, std::ios::binary | std::ios::trunc);
                        }
                        emit({{"value", nullptr}});
                        emit({{"done", true}});
                    } else if (method == "workspaceDirectories") {
                        if (!req.contains("directories") || !req["directories"].is_object()) {
                            emit({{"error", "Local computer request is invalid"}});
                            return;
                        }
                        const auto &dirs = req["directories"];
                        std::string action = dirs.value("action", "");
                        fs::create_directories(home, ec);
                        if (action == "ensure") {
                            if (dirs.contains("paths") && dirs["paths"].is_array()) {
                                for (const auto &p : dirs["paths"]) {
                                    if (call->cancelled.load()) return;
                                    if (!p.is_string()) continue;
                                    fs::path t;
                                    std::string terr;
                                    if (!resolve_workspace_target(home, p.get<std::string>() + "/.dir", false, t, terr)) {
                                        emit({{"error", terr}});
                                        return;
                                    }
                                }
                            }
                            emit({{"value", nlohmann::json::array()}});
                            emit({{"done", true}});
                        } else if (action == "list") {
                            nlohmann::json arr = nlohmann::json::array();
                            for (const char *par : {"bots", ".browser-profiles"}) {
                                fs::path pdir = home / par;
                                if (fs::is_directory(pdir, ec) && !fs::is_symlink(pdir, ec)) {
                                    for (const auto &ent : fs::directory_iterator(pdir, ec)) {
                                        arr.push_back(std::string(par) + "/" + ent.path().filename().string());
                                    }
                                }
                            }
                            emit({{"value", arr}});
                            emit({{"done", true}});
                        } else if (action == "remove") {
                            std::string par = dirs.value("parent", "");
                            if (par != "bots" && par != ".browser-profiles") {
                                emit({{"error", "Path escapes the computer workspace"}});
                                return;
                            }
                            fs::path pdir = home / par;
                            if (dirs.contains("names") && dirs["names"].is_array() &&
                                fs::is_directory(pdir, ec) && !fs::is_symlink(pdir, ec)) {
                                for (const auto &nm : dirs["names"]) {
                                    if (!nm.is_string()) continue;
                                    std::string s = nm.get<std::string>();
                                    if (s.empty() || s.find('/') != std::string::npos || s == "." || s == "..") continue;
                                    fs::path v = pdir / s;
                                    if (!fs::is_symlink(v, ec)) fs::remove_all(v, ec);
                                }
                            }
                            emit({{"value", nlohmann::json::array()}});
                            emit({{"done", true}});
                        } else {
                            emit({{"error", "Local computer request is invalid"}});
                        }
                    } else if (method == "listFiles") {
                        std::string rel_in = req.value("path", "");
                        std::string norm_rel;
                        if (!normalize_rel_path(rel_in, norm_rel)) {
                            emit({{"error", "Path escapes the computer workspace"}});
                            return;
                        }
                        fs::path target;
                        std::string terr;
                        if (!resolve_workspace_target(home, norm_rel, true, target, terr)) {
                            emit({{"error", terr}});
                            return;
                        }
                        fs::path resolved_home = fs::canonical(home, ec);
                        nlohmann::json arr = nlohmann::json::array();
                        if (fs::is_directory(target, ec)) {
                            for (const auto &ent : fs::directory_iterator(target, ec)) {
                                std::error_code e2;
                                fs::path rp = fs::canonical(ent.path(), e2);
                                if (e2 || !is_path_within(rp, resolved_home)) continue;
                                struct stat st{};
                                if (stat(rp.c_str(), &st) != 0) continue;
                                std::string child_rel = norm_rel.empty()
                                                            ? ent.path().filename().string()
                                                            : (norm_rel + "/" + ent.path().filename().string());
                                nlohmann::json item = {
                                    {"path", child_rel},
                                    {"kind", S_ISDIR(st.st_mode) ? "dir" : "file"},
                                    {"size", static_cast<int64_t>(st.st_size)},
                                };
                                if (S_ISREG(st.st_mode) && (st.st_mode & 0100)) {
                                    item["executable"] = true;
                                }
                                arr.push_back(std::move(item));
                            }
                        }
                        emit({{"value", arr}});
                        emit({{"done", true}});
                    } else if (method == "readFile") {
                        std::string rel_in = req.value("path", "");
                        size_t limit = max_file_bytes_;
                        if (req.contains("maxBytes") && req["maxBytes"].is_number_unsigned()) {
                            size_t rm = req["maxBytes"].get<size_t>();
                            if (rm > 0 && rm < limit) limit = rm;
                        }
                        fs::path target;
                        std::string terr;
                        if (!resolve_workspace_target(home, rel_in, true, target, terr)) {
                            emit({{"error", terr}});
                            return;
                        }
                        struct stat st{};
                        if (stat(target.c_str(), &st) != 0 || !S_ISREG(st.st_mode)) {
                            emit({{"error", "computer file not found"}});
                            return;
                        }
                        if (static_cast<size_t>(st.st_size) > limit) {
                            emit({{"error", "computer file exceeds " + std::to_string(limit) + " bytes"}});
                            return;
                        }
                        std::ifstream ifs(target, std::ios::binary);
                        std::string data((std::istreambuf_iterator<char>(ifs)), std::istreambuf_iterator<char>());
                        if (data.size() > limit) {
                            emit({{"error", "computer file exceeds " + std::to_string(limit) + " bytes"}});
                            return;
                        }
                        emit({{"value", base64_encode(reinterpret_cast<const uint8_t *>(data.data()), data.size())}});
                        emit({{"done", true}});
                    } else if (method == "writeFile") {
                        if (!req.contains("file") || !req["file"].is_object()) {
                            emit({{"error", "Local computer request is invalid"}});
                            return;
                        }
                        const auto &fobj = req["file"];
                        std::string rel = fobj.value("path", "");
                        std::string b64 = fobj.value("content", "");
                        bool executable = fobj.value("executable", false);
                        std::string raw;
                        if (!base64_decode(b64, raw)) {
                            emit({{"error", "Local computer request is invalid"}});
                            return;
                        }
                        if (raw.size() > max_file_bytes_) {
                            emit({{"error", "computer file exceeds " + std::to_string(max_file_bytes_) + " bytes"}});
                            return;
                        }
                        fs::create_directories(home, ec);
                        fs::path target;
                        std::string terr;
                        if (!resolve_workspace_target(home, rel, false, target, terr)) {
                            emit({{"error", terr}});
                            return;
                        }
                        mode_t mode = executable ? 0700 : 0600;
                        int fd = open(target.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_NOFOLLOW, mode);
                        if (fd < 0) {
                            emit({{"error", "Local computer operation failed"}});
                            return;
                        }
                        size_t off = 0;
                        while (off < raw.size()) {
                            ssize_t w = write(fd, raw.data() + off, raw.size() - off);
                            if (w <= 0) {
                                close(fd);
                                emit({{"error", "Local computer operation failed"}});
                                return;
                            }
                            off += static_cast<size_t>(w);
                        }
                        if (executable) fchmod(fd, 0700);
                        close(fd);
                        emit({{"value", nullptr}});
                        emit({{"done", true}});
                    } else if (method == "exportWorkspace") {
                        if (fs::is_directory(home, ec)) {
                            fs::path resolved_home = fs::canonical(home, ec);
                            for (auto it = fs::recursive_directory_iterator(resolved_home, ec);
                                 it != fs::recursive_directory_iterator(); it.increment(ec)) {
                                if (call->cancelled.load()) return;
                                std::string fname = it->path().filename().string();
                                if (it->is_symlink(ec)) { it.disable_recursion_pending(); continue; }
                                if (it->is_directory(ec) &&
                                    (fname == ".git" || fname == "node_modules" || fname == "__pycache__" || fname == ".cache")) {
                                    it.disable_recursion_pending();
                                    continue;
                                }
                                if (!it->is_regular_file(ec)) continue;
                                struct stat st{};
                                if (stat(it->path().c_str(), &st) != 0) continue;
                                if (static_cast<size_t>(st.st_size) > max_file_bytes_) {
                                    emit({{"error", "computer file exceeds " + std::to_string(max_file_bytes_) + " bytes"}});
                                    return;
                                }
                                std::ifstream ifs(it->path(), std::ios::binary);
                                std::string raw((std::istreambuf_iterator<char>(ifs)), std::istreambuf_iterator<char>());
                                std::string rel = fs::relative(it->path(), resolved_home, ec).generic_string();
                                emit({{"value", {
                                          {"path", rel},
                                          {"content", base64_encode(reinterpret_cast<const uint8_t *>(raw.data()), raw.size())},
                                          {"executable", static_cast<bool>(st.st_mode & 0100)},
                                      }}});
                            }
                        }
                        emit({{"done", true}});
                    } else if (method == "execute") {
                        if (!is_running()) {
                            emit({{"error", "Local computer stopped"}});
                            return;
                        }
                        if (!req.contains("command") || !req["command"].is_object()) {
                            emit({{"error", "Local computer request is invalid"}});
                            return;
                        }
                        const auto &cmd = req["command"];
                        std::vector<std::string> argv_strs;
                        if (cmd.contains("argv") && cmd["argv"].is_array()) {
                            for (const auto &a : cmd["argv"]) {
                                if (!a.is_string() || a.get<std::string>().find('\0') != std::string::npos) {
                                    argv_strs.clear();
                                    break;
                                }
                                argv_strs.push_back(a.get<std::string>());
                            }
                        }
                        if (argv_strs.empty()) {
                            emit({{"value", {{"type", "stderr"}, {"data", "command rejected\n"}}}});
                            emit({{"value", {{"type", "exit"}, {"code", 1}}}});
                            emit({{"done", true}});
                            return;
                        }

                        std::string req_cwd = cmd.value("cwd", "");
                        fs::path resolved_home = fs::weakly_canonical(home, ec);
                        fs::path uhome(user_home_dir());
                        fs::path cwd = (req_cwd.empty() || req_cwd == "/home/rakazo" || req_cwd == "/home/user")
                                           ? resolved_home
                                           : fs::weakly_canonical(resolved_home / req_cwd, ec);
                        if (!is_path_within(cwd, resolved_home) && !is_path_within(cwd, uhome)) {
                            emit({{"value", {{"type", "stderr"}, {"data", "path is outside this computer's home"}}}});
                            emit({{"value", {{"type", "exit"}, {"code", 1}}}});
                            emit({{"done", true}});
                            return;
                        }
                        fs::create_directories(cwd, ec);

                        int timeout_ms = kDefaultCmdTimeoutMs;
                        if (cmd.contains("timeoutMs") && cmd["timeoutMs"].is_number_integer()) {
                            int t = cmd["timeoutMs"].get<int>();
                            if (t > 0) timeout_ms = std::max(1000, std::min(t, kMaxCmdTimeoutMs));
                        }

                        std::vector<std::string> unset_keys;
                        if (cmd.contains("unsetEnv") && cmd["unsetEnv"].is_array()) {
                            for (const auto &u : cmd["unsetEnv"]) {
                                if (u.is_string()) unset_keys.push_back(u.get<std::string>());
                            }
                        }
                        std::vector<std::pair<std::string, std::string>> set_envs;
                        if (cmd.contains("env") && cmd["env"].is_object()) {
                            for (auto it = cmd["env"].begin(); it != cmd["env"].end(); ++it) {
                                if (it.value().is_string()) set_envs.emplace_back(it.key(), it.value().get<std::string>());
                            }
                        }

                        int out_p[2] = {-1, -1};
                        int err_p[2] = {-1, -1};
                        if (pipe(out_p) != 0 || pipe(err_p) != 0) {
                            if (out_p[0] >= 0) { close(out_p[0]); close(out_p[1]); }
                            if (err_p[0] >= 0) { close(err_p[0]); close(err_p[1]); }
                            emit({{"error", "Local computer operation failed"}});
                            return;
                        }

                        pid_t pid = fork();
                        if (pid == 0) {
                            setsid();
                            int devnull = open("/dev/null", O_RDONLY);
                            if (devnull >= 0) { dup2(devnull, STDIN_FILENO); close(devnull); }
                            dup2(out_p[1], STDOUT_FILENO);
                            dup2(err_p[1], STDERR_FILENO);
                            close(out_p[0]); close(out_p[1]);
                            close(err_p[0]); close(err_p[1]);
                            if (chdir(cwd.c_str()) != 0) _exit(126);
                            for (const auto &uk : unset_keys) unsetenv(uk.c_str());
                            if (::access("/usr/share/APPLaunch/bin/rakazo-kandao-focus", X_OK) == 0) {
                                setenv("RAKAZO_KANDAO_CTL", "/usr/share/APPLaunch/bin/rakazo-kandao-focus", 0);
                            }
                            for (const auto &kv : set_envs) setenv(kv.first.c_str(), kv.second.c_str(), 1);
                            std::vector<char *> cargv;
                            cargv.reserve(argv_strs.size() + 1);
                            for (auto &a : argv_strs) cargv.push_back(const_cast<char *>(a.c_str()));
                            cargv.push_back(nullptr);
                            execvp(cargv[0], cargv.data());
                            _exit(127);
                        }
                        close(out_p[1]);
                        close(err_p[1]);
                        if (pid < 0) {
                            close(out_p[0]);
                            close(err_p[0]);
                            emit({{"error", "Local computer operation failed"}});
                            return;
                        }
                        call->pid.store(pid);
                        fcntl(out_p[0], F_SETFL, O_NONBLOCK);
                        fcntl(err_p[0], F_SETFL, O_NONBLOCK);

                        auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
                        auto last_hb = std::chrono::steady_clock::now();
                        bool out_open = true, err_open = true;
                        bool aborted = false, timed_out = false;
                        int exit_status = 0;
                        bool reaped = false;

                        while (out_open || err_open || !reaped) {
                            auto now = std::chrono::steady_clock::now();
                            if (call->cancelled.load() || stop_.load() || epoch_.load() != my_epoch) {
                                aborted = true;
                                kill_pid_group(pid);
                                reaped = true;
                                break;
                            }
                            if (now >= deadline) {
                                timed_out = true;
                                kill_pid_group(pid);
                                reaped = true;
                                break;
                            }
                            if (std::chrono::duration_cast<std::chrono::seconds>(now - last_hb).count() >= kHeartbeatIntervalSec) {
                                emit({{"heartbeat", true}});
                                last_hb = now;
                            }
                            struct pollfd pfds[2];
                            int nfds = 0;
                            if (out_open) { pfds[nfds++] = {out_p[0], POLLIN, 0}; }
                            if (err_open) { pfds[nfds++] = {err_p[0], POLLIN, 0}; }
                            if (nfds > 0) {
                                poll(pfds, nfds, 100);
                                char buf[4096];
                                for (int i = 0; i < nfds; ++i) {
                                    if (!(pfds[i].revents & (POLLIN | POLLHUP | POLLERR))) continue;
                                    bool is_out = (pfds[i].fd == out_p[0]);
                                    ssize_t r = read(pfds[i].fd, buf, sizeof(buf));
                                    if (r > 0) {
                                        emit({{"value", {{"type", is_out ? "stdout" : "stderr"},
                                                         {"data", std::string(buf, static_cast<size_t>(r))}}}});
                                    } else if (r == 0 || (r < 0 && errno != EAGAIN && errno != EWOULDBLOCK)) {
                                        if (is_out) out_open = false;
                                        else err_open = false;
                                    }
                                }
                            } else {
                                std::this_thread::sleep_for(std::chrono::milliseconds(30));
                            }
                            if (!reaped) {
                                pid_t w = waitpid(pid, &exit_status, WNOHANG);
                                if (w == pid) reaped = true;
                            }
                        }

                        close(out_p[0]);
                        close(err_p[0]);
                        if (!reaped) {
                            kill_pid_group(pid);
                        }
                        call->pid.store(-1);

                        if (aborted) {
                            emit({{"value", {{"type", "stderr"}, {"data", "command aborted\n"}}}});
                            emit({{"value", {{"type", "exit"}, {"code", 130}}}});
                        } else if (timed_out) {
                            emit({{"value", {{"type", "stderr"}, {"data", "command timed out after " + std::to_string(timeout_ms) + " ms\n"}}}});
                            emit({{"value", {{"type", "exit"}, {"code", 124}}}});
                        } else if (WIFEXITED(exit_status)) {
                            emit({{"value", {{"type", "exit"}, {"code", WEXITSTATUS(exit_status)}}}});
                        } else if (WIFSIGNALED(exit_status)) {
                            emit({{"value", {{"type", "stderr"}, {"data", "command terminated by signal " + std::to_string(WTERMSIG(exit_status)) + "\n"}}}});
                            emit({{"value", {{"type", "exit"}, {"code", 1}}}});
                        } else {
                            emit({{"value", {{"type", "exit"}, {"code", 1}}}});
                        }
                        emit({{"done", true}});
                    } else {
                        emit({{"error", "Local computer request is invalid"}});
                    }
                };

                // Frame parsing state for fragmented WS messages
                std::string frag_buf;
                uint8_t frag_opcode = 0;
                auto last_ping = std::chrono::steady_clock::now();
                bool alive = true;
                bool ws_closed = false;

                while (!is_stale() && !ws_closed) {
                    // Drain outbound queue on I/O thread
                    while (!is_stale()) {
                        std::string next_frame;
                        {
                            std::lock_guard<std::mutex> lk(outbox->mtx);
                            if (outbox->frames.empty()) break;
                            next_frame = std::move(outbox->frames.front());
                            outbox->frames.pop_front();
                        }
                        if (!curl_send_all(curl, sockfd, next_frame.data(), next_frame.size(), is_stale)) {
                            ws_closed = true;
                            break;
                        }
                    }
                    if (ws_closed || is_stale()) break;

                    // Keepalive ping every 30s
                    auto now = std::chrono::steady_clock::now();
                    if (std::chrono::duration_cast<std::chrono::seconds>(now - last_ping).count() >= kPingIntervalSec) {
                        if (!alive) break;
                        alive = false;
                        std::string ping_f = build_ws_frame(0x9u, nullptr, 0);
                        if (!curl_send_all(curl, sockfd, ping_f.data(), ping_f.size(), is_stale)) break;
                        last_ping = now;
                    }

                    // Read any available bytes from TLS/TCP socket
                    char tmp[8192];
                    size_t n = 0;
                    CURLcode rrc = curl_easy_recv(curl, tmp, sizeof(tmp), &n);
                    if (rrc == CURLE_OK) {
                        if (n == 0) break;  // EOF
                        rx_buf.append(tmp, n);
                    } else if (rrc == CURLE_AGAIN) {
                        struct pollfd pfds[2] = {
                            {sockfd, POLLIN, 0},
                            {wake_pipe_[0], POLLIN, 0},
                        };
                        poll(pfds, wake_pipe_[0] >= 0 ? 2 : 1, 200);
                        if (wake_pipe_[0] >= 0 && (pfds[1].revents & POLLIN)) {
                            char drain[64];
                            while (read(wake_pipe_[0], drain, sizeof(drain)) > 0) {}
                        }
                    } else {
                        break;
                    }

                    // Parse all complete RFC 6455 frames currently in rx_buf
                    while (rx_buf.size() >= 2u) {
                        uint8_t b1 = static_cast<uint8_t>(rx_buf[0]);
                        uint8_t b2 = static_cast<uint8_t>(rx_buf[1]);
                        bool fin = (b1 & 0x80u) != 0;
                        uint8_t op = b1 & 0x0Fu;
                        bool masked = (b2 & 0x80u) != 0;
                        uint64_t plen = b2 & 0x7Fu;
                        size_t hdr_len = 2u;
                        if (plen == 126u) {
                            if (rx_buf.size() < 4u) break;
                            plen = (static_cast<uint64_t>(static_cast<uint8_t>(rx_buf[2])) << 8) |
                                   static_cast<uint64_t>(static_cast<uint8_t>(rx_buf[3]));
                            hdr_len = 4u;
                        } else if (plen == 127u) {
                            if (rx_buf.size() < 10u) break;
                            plen = 0;
                            for (int i = 0; i < 8; ++i) {
                                plen = (plen << 8) | static_cast<uint64_t>(static_cast<uint8_t>(rx_buf[2 + i]));
                            }
                            hdr_len = 10u;
                        }
                        if (plen > kMaxWsMessageBytes) { ws_closed = true; break; }
                        size_t mask_len = masked ? 4u : 0u;
                        if (rx_buf.size() < hdr_len + mask_len + static_cast<size_t>(plen)) break;

                        std::string payload = rx_buf.substr(hdr_len + mask_len, static_cast<size_t>(plen));
                        if (masked) {
                            for (size_t i = 0; i < payload.size(); ++i) {
                                payload[i] = static_cast<char>(static_cast<uint8_t>(payload[i]) ^
                                                               static_cast<uint8_t>(rx_buf[hdr_len + (i & 3u)]));
                            }
                        }
                        rx_buf.erase(0, hdr_len + mask_len + static_cast<size_t>(plen));
                        alive = true;

                        if (op == 0x8u) { ws_closed = true; break; }
                        if (op == 0x9u) {
                            push_out(build_ws_frame(0xAu, reinterpret_cast<const uint8_t *>(payload.data()),
                                                    std::min<size_t>(payload.size(), 125u)));
                            continue;
                        }
                        if (op == 0xAu) continue;

                        std::string full_msg;
                        uint8_t msg_op = op;
                        if (!fin) {
                            if (op != 0x0u) { frag_opcode = op; frag_buf.clear(); }
                            if (frag_buf.size() + payload.size() > kMaxWsMessageBytes) { ws_closed = true; break; }
                            frag_buf += payload;
                            continue;
                        } else if (op == 0x0u) {
                            if (frag_buf.size() + payload.size() > kMaxWsMessageBytes) { ws_closed = true; break; }
                            frag_buf += payload;
                            full_msg = std::move(frag_buf);
                            msg_op = frag_opcode;
                            frag_buf.clear();
                            frag_opcode = 0;
                        } else {
                            full_msg = std::move(payload);
                        }
                        if (msg_op != 0x1u) continue;  // text frames only

                        nlohmann::json msg;
                        try {
                            msg = nlohmann::json::parse(full_msg);
                        } catch (...) {
                            continue;
                        }
                        if (!msg.is_object()) continue;
                        std::string mtype = msg.value("type", "");
                        if (mtype == "revoked") {
                            token_revoked = true;
                            {
                                std::lock_guard<std::mutex> lk(mutex_);
                                device_id_.clear();
                                secure_wipe(device_token_);
                            }
                            if (on_cleared_) on_cleared_();
                            ws_closed = true;
                            break;
                        }
                        if (mtype == "cancel") {
                            std::string cid = msg.value("id", "");
                            std::lock_guard<std::mutex> lk(mutex_);
                            auto it = active_calls_.find(cid);
                            if (it != active_calls_.end()) {
                                it->second->cancelled.store(true);
                                pid_t p = it->second->pid.load();
                                if (p > 0) kill(-p, SIGTERM);
                            }
                            continue;
                        }
                        if (mtype == "request") {
                            std::string rid = msg.value("id", "");
                            if (rid.empty() || !msg.contains("request") || !msg["request"].is_object()) continue;
                            nlohmann::json req_body = msg["request"];
                            auto call = std::make_shared<ActiveCall>();
                            call->bot_id = req_body.value("botId", "");
                            call->run_id = req_body.value("runId", "");
                            bool accepted = false;
                            {
                                std::lock_guard<std::mutex> lk(mutex_);
                                if (active_calls_.count(rid) == 0 && active_calls_.size() < kMaxActiveCalls) {
                                    active_calls_[rid] = call;
                                    accepted = true;
                                }
                            }
                            if (!accepted) {
                                send_json_frame(rid, {{"error", "Local computer is busy. Try again shortly."}});
                                continue;
                            }
                            emit_status("connected", true, "");
                            std::thread([this, dispatch_request, rid, req_body, call, my_epoch]() {
                                dispatch_request(rid, req_body, call);
                                bool still_active = false;
                                {
                                    std::lock_guard<std::mutex> lk(mutex_);
                                    active_calls_.erase(rid);
                                    still_active = (!stop_.load() && epoch_.load() == my_epoch && enabled_);
                                }
                                if (still_active) emit_status("connected", true, "");
                            }).detach();
                        }
                    }
                }

                // Clean close frame & teardown
                {
                    std::lock_guard<std::mutex> lk(outbox->mtx);
                    outbox->closed = true;
                }
                std::string close_f = build_ws_frame(0x8u, nullptr, 0);
                size_t ignore = 0;
                curl_easy_send(curl, close_f.data(), close_f.size(), &ignore);
                {
                    std::lock_guard<std::mutex> lk(mutex_);
                    cancel_all_calls_locked();
                }
            }
        }

        curl_easy_cleanup(curl);

        if (is_stale()) {
            attempt = 0;
            continue;
        }
        if (token_revoked) {
            std::unique_lock<std::mutex> lk(mutex_);
            cv_.wait_for(lk, std::chrono::milliseconds(1500), is_stale);
            continue;
        }
        if (was_open &&
            std::chrono::duration_cast<std::chrono::seconds>(std::chrono::steady_clock::now() - opened_at).count() >=
                kPingIntervalSec) {
            attempt = 0;
        }
        if (was_open) emit_status("connecting", false, "Reconnecting...");
        int ceiling = std::min(60, 1 << std::min(attempt, 6));
        int wait_ms = 500 + static_cast<int>(rng() % static_cast<unsigned>(ceiling * 1000));
        attempt++;
        std::unique_lock<std::mutex> lk(mutex_);
        cv_.wait_for(lk, std::chrono::milliseconds(wait_ms), is_stale);
    }
}

}  // namespace rakazo
