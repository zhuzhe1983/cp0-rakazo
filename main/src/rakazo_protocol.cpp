#include "rakazo_protocol.h"

#include <arpa/inet.h>
#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <random>
#include <sstream>

namespace rakazo {
namespace {

std::string trim(const std::string &s) {
    size_t b = 0;
    while (b < s.size() && std::isspace(static_cast<unsigned char>(s[b]))) ++b;
    size_t e = s.size();
    while (e > b && std::isspace(static_cast<unsigned char>(s[e - 1]))) --e;
    return s.substr(b, e - b);
}

std::string to_lower(std::string s) {
    for (char &ch : s) ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
    return s;
}

std::string json_str(const nlohmann::json &obj, const char *key, const std::string &fallback = "") {
    if (!obj.is_object()) return fallback;
    auto it = obj.find(key);
    if (it == obj.end() || !it->is_string()) return fallback;
    return it->get<std::string>();
}

bool json_bool(const nlohmann::json &obj, const char *key, bool fallback = false) {
    if (!obj.is_object()) return fallback;
    auto it = obj.find(key);
    if (it == obj.end() || !it->is_boolean()) return fallback;
    return it->get<bool>();
}

int64_t json_i64(const nlohmann::json &obj, const char *key, int64_t fallback = -1) {
    if (!obj.is_object()) return fallback;
    auto it = obj.find(key);
    if (it == obj.end() || !it->is_number()) return fallback;
    if (it->is_number_integer()) return it->get<int64_t>();
    double d = it->get<double>();
    if (!std::isfinite(d)) return fallback;
    return static_cast<int64_t>(d);
}

bool has_control_chars(const std::string &s) {
    for (unsigned char c : s) {
        if (c < 32 || c == 127) return true;
    }
    return false;
}

std::string extract_cookie_token(const std::string &cookie_header) {
    const char *prefixes[] = {
        "__Secure-better-auth.session_token=",
        "better-auth.session_token=",
    };
    for (const char *prefix : prefixes) {
        size_t pos = cookie_header.find(prefix);
        if (pos == std::string::npos) continue;
        size_t start = pos + std::strlen(prefix);
        size_t end = cookie_header.find_first_of(";,", start);
        std::string raw = end == std::string::npos
                              ? cookie_header.substr(start)
                              : cookie_header.substr(start, end - start);
        std::string decoded = url_decode_token(trim(raw));
        if (!decoded.empty()) return decoded;
    }
    return "";
}

}  // namespace

void secure_wipe(std::string &s) {
    if (!s.empty()) {
        volatile char *p = &s[0];
        for (size_t i = 0; i < s.size(); ++i) p[i] = 0;
    }
    s.clear();
}

bool is_private_host(const std::string &host) {
    if (host == "localhost") return true;
    if (host.size() > 6 && host.compare(host.size() - 6, 6, ".local") == 0) return true;
    if (host.size() > 10 && host.compare(host.size() - 10, 10, ".localhost") == 0) return true;
    if (host.size() > 6 && host.compare(host.size() - 6, 6, ".ts.net") == 0) return true;

    if (host.size() >= 3 && host.front() == '[' && host.back() == ']') {
        std::string literal = host.substr(1, host.size() - 2);
        unsigned char bytes[16] = {0};
        if (inet_pton(AF_INET6, literal.c_str(), bytes) != 1) return false;
        bool loopback = (bytes[15] == 1);
        for (int i = 0; i < 15; ++i) {
            if (bytes[i] != 0) loopback = false;
        }
        return loopback || (bytes[0] & 0xFE) == 0xFC;
    }

    unsigned a = 0, b = 0, c = 0, d = 0;
    int consumed = 0;
    if (std::sscanf(host.c_str(), "%u.%u.%u.%u%n", &a, &b, &c, &d, &consumed) == 4 &&
        consumed == static_cast<int>(host.size()) && a <= 255 && b <= 255 && c <= 255 && d <= 255) {
        return a == 10 || a == 127 || (a == 192 && b == 168) ||
               (a == 172 && b >= 16 && b <= 31) || (a == 100 && b >= 64 && b <= 127);
    }
    return false;
}

bool normalize_server_url(const std::string &input, std::string &out_url, std::string &out_error) {
    out_url.clear();
    out_error.clear();
    std::string value = trim(input);
    if (value.empty()) {
        out_error = "Server URL is empty";
        return false;
    }
    if (value.size() > 240 || has_control_chars(value)) {
        out_error = "Invalid server URL";
        return false;
    }
    if (value.find("://") == std::string::npos) {
        value = "https://" + value;
    }
    bool plain_http = value.rfind("http://", 0) == 0;
    bool https = value.rfind("https://", 0) == 0;
    if (!plain_http && !https) {
        out_error = "Use https:// or local http://";
        return false;
    }

    size_t prefix = plain_http ? 7 : 8;
    while (value.size() > prefix && value.back() == '/') {
        value.pop_back();
    }
    std::string hostport = value.substr(prefix);
    if (hostport.empty() || hostport.find_first_of("/@?#\\ ") != std::string::npos) {
        out_error = "Enter host[:port] without path";
        return false;
    }

    std::string hostname;
    std::string port_str;
    if (hostport.front() == '[') {
        size_t close = hostport.find(']');
        if (close == std::string::npos) {
            out_error = "Invalid IPv6 host";
            return false;
        }
        hostname = hostport.substr(0, close + 1);
        if (close + 1 < hostport.size()) {
            if (hostport[close + 1] != ':') {
                out_error = "Invalid port separator";
                return false;
            }
            port_str = hostport.substr(close + 2);
        }
        std::string literal = hostport.substr(1, close - 1);
        unsigned char bytes[16] = {0};
        if (inet_pton(AF_INET6, literal.c_str(), bytes) != 1) {
            out_error = "Invalid IPv6 address";
            return false;
        }
    } else {
        size_t colon = hostport.find(':');
        if (colon != std::string::npos) {
            hostname = hostport.substr(0, colon);
            port_str = hostport.substr(colon + 1);
        } else {
            hostname = hostport;
        }
        if (hostname.empty()) {
            out_error = "Missing host name";
            return false;
        }
        for (unsigned char ch : hostname) {
            if (!std::isalnum(ch) && ch != '.' && ch != '-') {
                out_error = "Invalid character in host";
                return false;
            }
        }
    }

    if (!port_str.empty()) {
        unsigned long port = 0;
        for (unsigned char ch : port_str) {
            if (!std::isdigit(ch)) {
                out_error = "Invalid port number";
                return false;
            }
            port = port * 10 + static_cast<unsigned long>(ch - '0');
            if (port > 65535) {
                out_error = "Port out of range";
                return false;
            }
        }
        if (port == 0) {
            out_error = "Invalid port 0";
            return false;
        }
    } else if (hostport.back() == ':') {
        out_error = "Empty port";
        return false;
    }

    if (plain_http && !is_private_host(to_lower(hostname))) {
        out_error = "Public servers require https://";
        return false;
    }

    out_url = value;
    return true;
}

std::string url_decode_token(const std::string &encoded) {
    std::string out;
    out.reserve(encoded.size());
    for (size_t i = 0; i < encoded.size(); ++i) {
        unsigned char c = static_cast<unsigned char>(encoded[i]);
        if (c == '%') {
            if (i + 2 >= encoded.size()) return "";
            unsigned char h1 = static_cast<unsigned char>(encoded[i + 1]);
            unsigned char h2 = static_cast<unsigned char>(encoded[i + 2]);
            if (!std::isxdigit(h1) || !std::isxdigit(h2)) return "";
            auto hex = [](unsigned char ch) -> unsigned {
                if (ch >= '0' && ch <= '9') return ch - '0';
                return static_cast<unsigned>(std::tolower(ch) - 'a' + 10);
            };
            c = static_cast<unsigned char>((hex(h1) << 4) | hex(h2));
            i += 2;
        }
        if (c < 33 || c > 126) return "";
        out.push_back(static_cast<char>(c));
    }
    return out;
}

std::string extract_signed_token(const std::vector<std::pair<std::string, std::string>> &headers,
                                 const std::string &body_json) {
    // 1. Prefer set-auth-token response header (Better Auth bearer plugin)
    for (const auto &kv : headers) {
        if (to_lower(kv.first) == "set-auth-token") {
            std::string decoded = url_decode_token(trim(kv.second));
            if (!decoded.empty()) return decoded;
        }
    }
    // 2. Fallback to set-cookie better-auth.session_token
    for (const auto &kv : headers) {
        if (to_lower(kv.first) == "set-cookie") {
            std::string tok = extract_cookie_token(kv.second);
            if (!tok.empty()) return tok;
        }
    }
    // 3. Fallback to JSON body token or session.token
    if (!body_json.empty()) {
        try {
            auto j = nlohmann::json::parse(body_json);
            std::string tok = json_str(j, "token");
            if (tok.empty() && j.contains("session") && j["session"].is_object()) {
                tok = json_str(j["session"], "token");
            }
            if (!tok.empty()) {
                std::string decoded = url_decode_token(trim(tok));
                return decoded.empty() ? trim(tok) : decoded;
            }
        } catch (...) {
        }
    }
    return "";
}

std::string generate_client_nonce() {
    unsigned char bytes[16] = {0};
    std::ifstream urandom("/dev/urandom", std::ios::binary);
    if (urandom.good()) {
        urandom.read(reinterpret_cast<char *>(bytes), sizeof(bytes));
    } else {
        std::random_device rd;
        for (size_t i = 0; i < sizeof(bytes); ++i) {
            bytes[i] = static_cast<unsigned char>(rd() & 0xFF);
        }
    }
    bytes[6] = static_cast<unsigned char>((bytes[6] & 0x0F) | 0x40);
    bytes[8] = static_cast<unsigned char>((bytes[8] & 0x3F) | 0x80);
    char buf[48];
    std::snprintf(buf, sizeof(buf),
                  "cp0-%02x%02x%02x%02x-%02x%02x-%02x%02x-%02x%02x-%02x%02x%02x%02x%02x%02x",
                  bytes[0], bytes[1], bytes[2], bytes[3],
                  bytes[4], bytes[5], bytes[6], bytes[7],
                  bytes[8], bytes[9], bytes[10], bytes[11],
                  bytes[12], bytes[13], bytes[14], bytes[15]);
    return std::string(buf);
}

uint32_t bot_color_hex(const std::string &color_name) {
    std::string c = to_lower(trim(color_name));
    if (c.size() == 7 && c[0] == '#') {
        unsigned int val = 0;
        if (std::sscanf(c.c_str() + 1, "%x", &val) == 1) return val & 0xFFFFFFu;
    }
    if (c == "orange" || c == "forge" || c == "forge-orange" || c == "forge_orange") return 0xFF781Cu;
    if (c == "violet" || c == "purple") return 0xA97EFEu;
    if (c == "emerald" || c == "green") return 0x00C972u;
    if (c == "cyan" || c == "teal" || c == "cyber-cyan") return 0x1CC3B0u;
    if (c == "blue" || c == "cobalt" || c == "cobalt-blue") return 0x2A92FEu;
    if (c == "amber" || c == "gold" || c == "yellow" || c == "amber-gold") return 0xFFAF38u;
    if (c == "bronze" || c == "brown" || c == "caramel") return 0xA27952u;
    if (c == "red" || c == "crimson") return 0xFF3E51u;
    if (c == "pink" || c == "neon-pink") return 0xFF5EB1u;
    if (c == "slate" || c == "silver" || c == "gray" || c == "grey") return 0x94A3B8u;
    if (c == "white") return 0xFFFFFFu;
    return 0xFF781Cu;  // Rakazo Forge Orange default
}

std::string truncate_utf8(const std::string &s, size_t max_bytes) {
    if (s.size() <= max_bytes) return s;
    if (max_bytes < 4) return s.substr(0, max_bytes);
    size_t n = max_bytes - 3;
    while (n > 0 && (static_cast<unsigned char>(s[n]) & 0xC0) == 0x80) --n;
    return s.substr(0, n) + "...";
}

bool is_safe_remote_image_url(const std::string &url) {
    std::string v = trim(url);
    bool is_https = (v.rfind("https://", 0) == 0);
    bool is_http = (v.rfind("http://", 0) == 0);
    if (!is_https && !is_http) return false;
    size_t start = is_https ? 8 : 7;
    size_t end = v.find_first_of("/?#", start);
    std::string hostport = (end == std::string::npos) ? v.substr(start) : v.substr(start, end - start);
    if (hostport.empty() || hostport.find('@') != std::string::npos) return false;
    std::string host;
    if (hostport.front() == '[') {
        size_t close = hostport.find(']');
        if (close == std::string::npos) return false;
        host = hostport.substr(0, close + 1);
    } else {
        size_t colon = hostport.find(':');
        host = (colon == std::string::npos) ? hostport : hostport.substr(0, colon);
    }
    if (host.empty()) return false;
    if (is_https) return true;
    return is_private_host(to_lower(host));
}

std::vector<MarkdownImageRef> extract_markdown_images(const std::string &md) {
    std::vector<MarkdownImageRef> out;
    std::istringstream iss(md);
    std::string line;
    bool in_fence = false;
    while (std::getline(iss, line)) {
        std::string tr = trim(line);
        if (tr.rfind("```", 0) == 0) {
            in_fence = !in_fence;
            continue;
        }
        if (in_fence) continue;
        size_t pos = 0;
        while ((pos = line.find("![", pos)) != std::string::npos) {
            size_t cb = line.find(']', pos + 2);
            if (cb == std::string::npos || cb + 1 >= line.size() || line[cb + 1] != '(') {
                pos += 2;
                continue;
            }
            size_t cp = line.find(')', cb + 2);
            if (cp == std::string::npos) break;
            std::string alt = trim(line.substr(pos + 2, cb - pos - 2));
            std::string inner = trim(line.substr(cb + 2, cp - cb - 2));
            // Strip optional markdown title: ![alt](https://... "title") or <url>
            std::string url = inner;
            if (!url.empty() && url.front() == '<') {
                size_t gt = url.find('>');
                if (gt != std::string::npos) url = trim(url.substr(1, gt - 1));
            } else {
                size_t ws = url.find_first_of(" \t\r\n");
                if (ws != std::string::npos) url = url.substr(0, ws);
            }
            bool is_inline_data = (url.rfind("data:image/", 0) == 0 &&
                                   url.find(";base64,") != std::string::npos &&
                                   url.size() <= 4u * 1024u * 1024u);
            if (!url.empty() && (is_inline_data || is_safe_remote_image_url(url))) {
                bool dup = false;
                for (const auto &e : out) {
                    if (e.url == url) { dup = true; break; }
                }
                if (!dup) out.push_back({alt, url});
            }
            pos = cp + 1;
        }
    }
    return out;
}

std::string format_markdown_compact(const std::string &md, bool strip_images) {
    std::string out;
    out.reserve(md.size());
    std::istringstream iss(md);
    std::string line;
    bool in_fence = false;
    bool first = true;
    while (std::getline(iss, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();

        std::string trimmed = trim(line);
        if (trimmed.rfind("```", 0) == 0) {
            if (!first) out.push_back('\n');
            first = false;
            in_fence = !in_fence;
            if (in_fence && trimmed.size() > 3) {
                out += "[" + trimmed.substr(3) + "]";
            } else if (!in_fence) {
                out += "---";
            } else {
                out += "[code]";
            }
            continue;
        }
        if (in_fence) {
            if (!first) out.push_back('\n');
            first = false;
            out += "  " + line;
            continue;
        }

        // Strip markdown heading hashes cleanly
        size_t i = 0;
        while (i < line.size() && line[i] == '#') ++i;
        if (i > 0 && i <= 6 && i < line.size() && line[i] == ' ') {
            line = line.substr(i + 1);
        }

        // Convert bullet prefixes to compact middle dot
        if (line.rfind("- ", 0) == 0 || line.rfind("* ", 0) == 0) {
            line = "• " + line.substr(2);
        } else if (line.rfind("> ", 0) == 0) {
            line = "│ " + line.substr(2);
        }

        // Strip inline bold/code markers while preserving text, handling ![alt](url) and [label](url)
        std::string cleaned;
        cleaned.reserve(line.size());
        for (size_t k = 0; k < line.size(); ++k) {
            if (k + 1 < line.size() &&
                ((line[k] == '*' && line[k + 1] == '*') || (line[k] == '_' && line[k + 1] == '_'))) {
                ++k;
                continue;
            }
            if (line[k] == '!' && k + 1 < line.size() && line[k + 1] == '[') {
                size_t close_b = line.find(']', k + 2);
                if (close_b != std::string::npos && close_b + 1 < line.size() && line[close_b + 1] == '(') {
                    size_t close_p = line.find(')', close_b + 2);
                    if (close_p != std::string::npos) {
                        if (!strip_images) {
                            std::string alt = trim(line.substr(k + 2, close_b - k - 2));
                            cleaned += "[img: " + (alt.empty() ? std::string("web") : alt) + "]";
                        }
                        k = close_p;
                        continue;
                    }
                }
            }
            if (line[k] == '[') {
                size_t close_b = line.find(']', k + 1);
                if (close_b != std::string::npos && close_b + 1 < line.size() && line[close_b + 1] == '(') {
                    size_t close_p = line.find(')', close_b + 2);
                    if (close_p != std::string::npos) {
                        cleaned.append(line, k + 1, close_b - k - 1);
                        k = close_p;
                        continue;
                    }
                }
            }
            cleaned.push_back(line[k]);
        }
        if (strip_images && trim(cleaned).empty() && trimmed.find("![") != std::string::npos) {
            continue;
        }
        if (!first) out.push_back('\n');
        first = false;
        out += cleaned;
    }
    return out;
}

nlohmann::json wrap_orpc_input(const nlohmann::json &input) {
    nlohmann::json envelope = nlohmann::json::object();
    envelope["json"] = input.is_null() ? nlohmann::json::object() : input;
    return envelope;
}

bool unwrap_orpc_response(const std::string &body, nlohmann::json &out_json, std::string &out_error) {
    out_error.clear();
    if (body.empty()) {
        out_error = "Empty response";
        return false;
    }
    try {
        auto parsed = nlohmann::json::parse(body);
        if (parsed.is_object() && parsed.contains("json")) {
            out_json = parsed["json"];
            return true;
        }
        out_json = parsed;
        return true;
    } catch (const std::exception &ex) {
        out_error = std::string("Invalid JSON: ") + ex.what();
        return false;
    }
}

bool parse_health_response(const std::string &body, std::string &out_version, std::string &out_error) {
    nlohmann::json data;
    if (!unwrap_orpc_response(body, data, out_error)) return false;
    if (!data.is_object() || !json_bool(data, "ok", false)) {
        out_error = "Not a healthy Rakazo server";
        return false;
    }
    out_version = json_str(data, "version", "ok");
    return true;
}

bool parse_auth_capabilities(const std::string &body, ServerCapabilities &out_caps) {
    try {
        auto j = nlohmann::json::parse(body);
        if (!j.is_object()) return false;
        out_caps.checked = true;
        out_caps.password_auth = json_bool(j, "passwordAuth", true);
        out_caps.email_code = json_bool(j, "emailCode", false);
        out_caps.registration_open = json_bool(j, "registrationOpen", false);
        out_caps.demo_email.clear();
        out_caps.demo_password.clear();
        if (j.contains("demoAccount") && j["demoAccount"].is_object()) {
            out_caps.demo_email = json_str(j["demoAccount"], "email");
            out_caps.demo_password = json_str(j["demoAccount"], "password");
        }
        return true;
    } catch (...) {
        return false;
    }
}

bool parse_me_response(const nlohmann::json &data, UserProfile &out_me) {
    if (!data.is_object()) return false;
    out_me.user_id = json_str(data, "userId");
    out_me.email = json_str(data, "email");
    out_me.name = json_str(data, "name");
    out_me.space_id = json_str(data, "spaceId");
    out_me.default_provider = json_str(data, "defaultProvider");
    out_me.default_model = json_str(data, "defaultModel");
    out_me.needs_model = json_bool(data, "needsModel", false);
    out_me.stream_replies_pref = -1;
    if (data.contains("chatPreferences") && data["chatPreferences"].is_object()) {
        const auto &cp = data["chatPreferences"];
        if (cp.contains("streamReplies") && cp["streamReplies"].is_boolean()) {
            out_me.stream_replies_pref = cp["streamReplies"].get<bool>() ? 1 : 0;
        }
    }
    return !out_me.user_id.empty() || !out_me.email.empty();
}

bool parse_organizations_response(const nlohmann::json &data,
                                  std::vector<Organization> &out_orgs,
                                  std::string &out_active_org) {
    if (!data.is_object() || !data.contains("organizations") || !data["organizations"].is_array()) {
        return false;
    }
    out_orgs.clear();
    out_active_org = json_str(data, "activeOrganizationId");
    for (const auto &item : data["organizations"]) {
        if (!item.is_object()) continue;
        Organization org;
        org.id = json_str(item, "id");
        org.name = json_str(item, "name");
        org.default_space_id = json_str(item, "defaultSpaceId");
        if (item.contains("spaceIds") && item["spaceIds"].is_array()) {
            for (const auto &sid : item["spaceIds"]) {
                if (sid.is_string()) org.space_ids.push_back(sid.get<std::string>());
            }
        }
        if (!org.id.empty()) out_orgs.push_back(std::move(org));
    }
    return true;
}

bool parse_spaces_response(const nlohmann::json &data,
                           std::vector<SpaceInfo> &out_spaces,
                           std::vector<ChatItem> &out_chats,
                           std::string &out_current_space_id) {
    if (!data.is_object() || !data.contains("spaces") || !data["spaces"].is_array()) {
        return false;
    }
    out_spaces.clear();
    out_chats.clear();
    out_current_space_id.clear();
    if (data.contains("current") && data["current"].is_object()) {
        out_current_space_id = json_str(data["current"], "id");
    }

    auto add_chat = [&](const nlohmann::json &c, const std::string &space_id, bool is_group, SpaceInfo &sp) {
        if (!c.is_object()) return;
        ChatItem item;
        item.id = json_str(c, "id");
        if (item.id.empty()) return;
        item.space_id = space_id;
        item.name = json_str(c, "name", is_group ? "Group" : "Bot");
        item.description = json_str(c, "description");
        item.color = json_str(c, "color");
        item.preview = json_str(c, "preview");
        item.thread_id = json_str(c, "threadId");
        item.status = json_str(c, "status", "idle");
        item.thread_status = json_str(c, "threadStatus");
        item.updated_at = json_str(c, "updatedAt");
        item.is_group = is_group;
        item.pinned = json_bool(c, "pinned", false);
        item.unread = json_bool(c, "unread", false);
        if (is_group && c.contains("members") && c["members"].is_array()) {
            item.member_count = static_cast<int>(c["members"].size());
        }
        if (item.unread) sp.unread_count++;
        if (is_group) sp.group_count++;
        else sp.bot_count++;
        out_chats.push_back(std::move(item));
    };

    for (const auto &s : data["spaces"]) {
        if (!s.is_object()) continue;
        SpaceInfo sp;
        sp.id = json_str(s, "id");
        if (sp.id.empty()) continue;
        sp.name = json_str(s, "name", "Workspace");
        sp.is_default = json_bool(s, "isDefault", false);
        sp.shared = json_bool(s, "shared", false);
        if (s.contains("bots") && s["bots"].is_array()) {
            for (const auto &b : s["bots"]) add_chat(b, sp.id, false, sp);
        }
        if (s.contains("groups") && s["groups"].is_array()) {
            for (const auto &g : s["groups"]) add_chat(g, sp.id, true, sp);
        }
        out_spaces.push_back(std::move(sp));
    }

    if (out_current_space_id.empty() && !out_spaces.empty()) {
        out_current_space_id = out_spaces.front().id;
    }
    return true;
}

bool parse_chat_message(const nlohmann::json &msg_json, ChatMessage &out_msg) {
    if (!msg_json.is_object()) return false;
    out_msg = ChatMessage{};
    out_msg.id = json_str(msg_json, "id");
    if (out_msg.id.empty()) out_msg.id = json_str(msg_json, "messageId");
    out_msg.thread_id = json_str(msg_json, "threadId");
    out_msg.run_id = json_str(msg_json, "runId");
    out_msg.role = json_str(msg_json, "role", "bot");
    out_msg.seq = json_i64(msg_json, "seq", 0);
    out_msg.created_at = json_str(msg_json, "createdAt");

    if (msg_json.contains("author") && msg_json["author"].is_object()) {
        out_msg.author_name = json_str(msg_json["author"], "name");
    }

    if (!msg_json.contains("blocks") || !msg_json["blocks"].is_array()) {
        return !out_msg.id.empty();
    }

    for (const auto &b : msg_json["blocks"]) {
        if (!b.is_object()) continue;
        std::string kind = json_str(b, "kind");
        if (kind == "text") {
            std::string t = json_str(b, "text");
            if (!t.empty()) {
                if (!out_msg.text.empty()) out_msg.text += "\n";
                out_msg.text += t;
            }
        } else if (kind == "delivery" || kind == "meta") {
            // Hidden internal prompt / metadata block
            continue;
        } else if (kind == "progress") {
            // Transient progress block; keep text only if message has nothing else
            std::string t = json_str(b, "text");
            if (!t.empty() && out_msg.text.empty()) {
                out_msg.text = t;
            }
        } else if (kind == "steps") {
            if (b.contains("steps") && b["steps"].is_array()) {
                int total = 0;
                std::string first_label;
                for (const auto &st : b["steps"]) {
                    if (!st.is_object()) continue;
                    int cnt = static_cast<int>(json_i64(st, "count", 1));
                    total += (cnt > 0 ? cnt : 1);
                    std::string lbl = json_str(st, "label");
                    if (!lbl.empty()) {
                        if (first_label.empty()) first_label = lbl;
                        if (out_msg.steps_items.size() < 4) {
                            out_msg.steps_items.push_back(cnt > 1 ? (lbl + " x" + std::to_string(cnt)) : lbl);
                        }
                    }
                }
                int64_t dur_ms = json_i64(b, "durationMs", -1);
                std::ostringstream oss;
                oss << total << (total == 1 ? " step" : " steps");
                if (!first_label.empty()) oss << ": " << truncate_utf8(first_label, 28);
                if (dur_ms >= 0) {
                    char dbuf[24];
                    std::snprintf(dbuf, sizeof(dbuf), " (%.1fs)", static_cast<double>(dur_ms) / 1000.0);
                    oss << dbuf;
                }
                out_msg.steps_summary = oss.str();
            }
        } else if (kind == "card") {
            if (b.contains("lines") && b["lines"].is_array()) {
                for (const auto &ln : b["lines"]) {
                    if (!ln.is_object()) continue;
                    CardLine cl;
                    cl.key = json_str(ln, "k");
                    cl.value = json_str(ln, "v");
                    if (!cl.key.empty() || !cl.value.empty()) {
                        out_msg.card_lines.push_back(std::move(cl));
                    }
                }
            }
        } else if (kind == "image" || kind == "file") {
            AttachmentInfo att;
            att.kind = kind;
            att.artifact_id = json_str(b, "artifactId");
            att.name = json_str(b, "name", kind == "image" ? "image" : "file");
            att.mime_type = json_str(b, "mimeType");
            out_msg.attachments.push_back(std::move(att));
        } else if (kind == "ask") {
            AskPrompt ask;
            ask.message_id = out_msg.id;
            ask.run_id = out_msg.run_id;
            ask.kind = "ask";
            ask.title = json_str(b, "title");
            ask.question = json_str(b, "question");
            if (ask.question.empty()) ask.question = json_str(b, "prompt");
            if (ask.question.empty()) ask.question = json_str(b, "text");
            ask.summary = json_str(b, "summary");
            if (ask.summary.empty()) ask.summary = json_str(b, "detail");
            ask.approval_effect_id = json_str(b, "approvalEffectId");
            ask.input_type = json_str(b, "input");
            std::string status = json_str(b, "status");
            ask.answered = (status == "answered" || status == "dismissed" || status == "expired") ||
                           (b.contains("answer") && b["answer"].is_string() && !b["answer"].get<std::string>().empty());
            ask.answer_label = json_str(b, "answer");
            if (b.contains("actions") && b["actions"].is_array()) {
                for (const auto &act : b["actions"]) {
                    if (!act.is_object()) continue;
                    AskAction a;
                    a.id = json_str(act, "id");
                    a.label = json_str(act, "label", a.id);
                    if (!a.id.empty()) ask.actions.push_back(std::move(a));
                }
            }
            if (ask.actions.empty() && !ask.approval_effect_id.empty()) {
                ask.actions.push_back({"allow", "Allow", ""});
                ask.actions.push_back({"always", "Always", ""});
                ask.actions.push_back({"deny", "Deny", ""});
            }
            out_msg.asks.push_back(std::move(ask));
        } else if (kind == "choice") {
            AskPrompt ask;
            ask.message_id = out_msg.id;
            ask.run_id = out_msg.run_id;
            ask.kind = "choice";
            ask.question = json_str(b, "question");
            std::string ans_id = json_str(b, "answerId");
            ask.answered = !ans_id.empty();
            if (b.contains("options") && b["options"].is_array()) {
                for (const auto &opt : b["options"]) {
                    if (!opt.is_object()) continue;
                    AskAction a;
                    a.id = json_str(opt, "id");
                    a.letter = json_str(opt, "letter");
                    a.label = json_str(opt, "label", a.id);
                    if (a.id == ans_id) ask.answer_label = a.label;
                    if (!a.id.empty()) ask.actions.push_back(std::move(a));
                }
            }
            out_msg.asks.push_back(std::move(ask));
        } else if (kind == "tool_question") {
            AskPrompt ask;
            ask.message_id = out_msg.id;
            ask.run_id = out_msg.run_id;
            ask.kind = "tool_question";
            ask.title = json_str(b, "toolName", "Tool Request");
            ask.question = json_str(b, "message");
            if (ask.question.empty()) ask.question = json_str(b, "question");
            std::string status = json_str(b, "status");
            ask.answered = (status == "answered" || status == "accepted" || status == "declined");
            ask.answer_label = status;
            ask.actions.push_back({"accept", "Accept", ""});
            ask.actions.push_back({"decline", "Decline", ""});
            out_msg.asks.push_back(std::move(ask));
        } else if (kind == "routine_event") {
            std::string name = json_str(b, "routineName", "Routine");
            std::string ev_text = json_str(b, "text");
            if (!out_msg.text.empty()) out_msg.text += "\n";
            out_msg.text += "[" + name + "]" + (ev_text.empty() ? "" : (" " + ev_text));
        } else {
            out_msg.needs_companion = true;
        }
    }
    return !out_msg.id.empty();
}

bool parse_thread_snapshot(const nlohmann::json &data,
                           const std::string &space_id,
                           const std::string &chat_id,
                           bool is_group,
                           ThreadView &out_thread) {
    if (!data.is_object() || !data.contains("messages") || !data["messages"].is_array()) {
        return false;
    }
    out_thread.space_id = space_id;
    out_thread.chat_id = chat_id;
    out_thread.is_group = is_group;
    out_thread.thread_id = json_str(data, "threadId");
    out_thread.cursor = json_i64(data, "cursor", -1);
    if (data.contains("olderCursor") && data["olderCursor"].is_number()) {
        out_thread.older_cursor = json_i64(data, "olderCursor", -1);
    } else {
        out_thread.older_cursor = -1;
    }

    out_thread.messages.clear();
    for (const auto &m : data["messages"]) {
        ChatMessage parsed;
        if (parse_chat_message(m, parsed)) {
            if (!parsed.text.empty() || !parsed.asks.empty() || !parsed.attachments.empty() ||
                !parsed.card_lines.empty() || !parsed.steps_summary.empty() || parsed.needs_companion) {
                out_thread.messages.push_back(std::move(parsed));
            }
        }
    }

    out_thread.run_id.clear();
    out_thread.run_status.clear();
    out_thread.run_error.clear();
    out_thread.run_retryable = false;

    auto absorb_run = [&](const nlohmann::json &r) {
        if (!r.is_object()) return;
        std::string st = json_str(r, "status");
        if (st.empty()) return;
        bool waiting = (st == "waiting_input" || st == "waiting_takeover");
        bool active = (st == "queued" || st == "leased" || st == "running");
        if (out_thread.run_status.empty() || waiting ||
            (active && !out_thread.is_waiting_input())) {
            out_thread.run_id = json_str(r, "id");
            out_thread.run_status = st;
            out_thread.run_error = json_str(r, "error");
            out_thread.run_retryable = json_bool(r, "retryable", false);
        }
    };

    if (data.contains("run") && data["run"].is_object()) {
        absorb_run(data["run"]);
    }
    if (data.contains("activeRuns") && data["activeRuns"].is_array()) {
        for (const auto &r : data["activeRuns"]) absorb_run(r);
    }

    if (!out_thread.is_running()) {
        out_thread.live_progress_text.clear();
        out_thread.live_activity_text.clear();
    }
    out_thread.loaded = true;
    out_thread.loading_older = false;
    out_thread.content_revision++;
    return true;
}

bool parse_older_messages(const nlohmann::json &data,
                          std::vector<ChatMessage> &out_messages,
                          int64_t &out_older_cursor) {
    if (!data.is_object() || !data.contains("messages") || !data["messages"].is_array()) {
        return false;
    }
    out_messages.clear();
    for (const auto &m : data["messages"]) {
        ChatMessage parsed;
        if (parse_chat_message(m, parsed)) {
            if (!parsed.text.empty() || !parsed.asks.empty() || !parsed.attachments.empty() ||
                !parsed.card_lines.empty() || !parsed.steps_summary.empty() || parsed.needs_companion) {
                out_messages.push_back(std::move(parsed));
            }
        }
    }
    if (data.contains("olderCursor") && data["olderCursor"].is_number()) {
        out_older_cursor = json_i64(data, "olderCursor", -1);
    } else {
        out_older_cursor = -1;
    }
    return true;
}

bool parse_runs_list(const nlohmann::json &data, std::vector<ActiveRunInfo> &out_runs) {
    if (!data.is_object() || !data.contains("runs") || !data["runs"].is_array()) {
        return false;
    }
    out_runs.clear();
    for (const auto &r : data["runs"]) {
        if (!r.is_object()) continue;
        ActiveRunInfo info;
        info.run_id = json_str(r, "runId");
        if (info.run_id.empty()) info.run_id = json_str(r, "id");
        info.bot_id = json_str(r, "botId");
        info.bot_name = json_str(r, "botName");
        info.group_id = json_str(r, "groupId");
        info.group_name = json_str(r, "groupName");
        info.thread_id = json_str(r, "threadId");
        info.status = json_str(r, "status");
        info.trigger = json_str(r, "trigger");
        info.prompt_snippet = json_str(r, "promptSnippet");
        info.error = json_str(r, "error");
        info.retryable = json_bool(r, "retryable", false);
        info.updated_at = json_str(r, "updatedAt");
        if (!info.run_id.empty()) out_runs.push_back(std::move(info));
    }
    return true;
}

bool parse_routines_list(const nlohmann::json &data, std::vector<RoutineInfo> &out_routines) {
    const nlohmann::json *arr = nullptr;
    if (data.is_array()) {
        arr = &data;
    } else if (data.is_object() && data.contains("routines") && data["routines"].is_array()) {
        arr = &data["routines"];
    } else {
        return false;
    }
    out_routines.clear();
    for (const auto &r : *arr) {
        if (!r.is_object()) continue;
        RoutineInfo info;
        info.id = json_str(r, "id");
        info.bot_id = json_str(r, "botId");
        info.name = json_str(r, "name", "Routine");
        info.prompt = json_str(r, "prompt");
        info.timezone = json_str(r, "timezone");
        info.active = json_bool(r, "active", false);
        info.notify = json_bool(r, "notify", false);
        info.last_run_at = json_str(r, "lastRunAt");
        info.next_run_at = json_str(r, "nextRunAt");
        if (r.contains("crons") && r["crons"].is_array()) {
            for (const auto &c : r["crons"]) {
                if (!c.is_string()) continue;
                if (!info.crons.empty()) info.crons += ", ";
                info.crons += c.get<std::string>();
            }
        } else if (r.contains("cron") && r["cron"].is_string()) {
            info.crons = r["cron"].get<std::string>();
        }
        if (!info.id.empty()) out_routines.push_back(std::move(info));
    }
    return true;
}

bool apply_thread_sse_event(ThreadView &view, const nlohmann::json &event, bool &needs_resync) {
    needs_resync = false;
    if (!event.is_object()) return false;
    std::string type = json_str(event, "type");
    if (type.empty() || type == "heartbeat") return false;

    int64_t seq = json_i64(event, "seq", -1);
    if (seq > view.cursor) {
        view.cursor = seq;
    }

    const nlohmann::json payload =
        (event.contains("payload") && event["payload"].is_object())
            ? event["payload"]
            : nlohmann::json::object();

    if (type == "run.started") {
        view.run_status = "running";
        std::string rid = json_str(event, "runId");
        if (!rid.empty()) view.run_id = rid;
        view.run_error.clear();
        view.live_activity_text = "Thinking...";
        view.content_revision++;
        return true;
    }
    if (type == "thread.progress") {
        view.run_status = "running";
        std::string rid = json_str(event, "runId");
        if (!rid.empty()) view.run_id = rid;
        bool reset = json_bool(payload, "reset", false);
        bool activity = json_bool(payload, "activity", false);
        std::string delta = json_str(payload, "delta");
        std::string text = json_str(payload, "text");
        if (activity) {
            if (!text.empty()) view.live_activity_text = text;
            else if (!delta.empty()) view.live_activity_text = delta;
        } else {
            if (reset) view.live_progress_text.clear();
            if (!text.empty()) {
                view.live_progress_text = text;
            } else if (!delta.empty()) {
                view.live_progress_text += delta;
            }
            if (view.live_progress_text.size() > 16384) {
                view.live_progress_text = view.live_progress_text.substr(view.live_progress_text.size() - 16384);
            }
        }
        view.content_revision++;
        return true;
    }
    if (type == "agent.tool.called") {
        std::string tname = json_str(payload, "name");
        if (!tname.empty()) {
            view.live_activity_text = "Tool: " + tname;
            view.content_revision++;
            return true;
        }
        return false;
    }
    if (type == "agent.tool.completed") {
        view.live_activity_text = "Thinking...";
        view.content_revision++;
        return true;
    }
    if (type == "thread.message.created" || type == "thread.message.updated") {
        ChatMessage msg;
        nlohmann::json merged = payload;
        if (!merged.contains("threadId") && event.contains("threadId")) merged["threadId"] = event["threadId"];
        if (!merged.contains("runId") && event.contains("runId")) merged["runId"] = event["runId"];
        if (!merged.contains("seq") && seq >= 0) merged["seq"] = seq;
        if (!merged.contains("createdAt") && event.contains("createdAt")) merged["createdAt"] = event["createdAt"];
        if (parse_chat_message(merged, msg)) {
            if (msg.text.empty() && msg.asks.empty() && msg.attachments.empty() &&
                msg.card_lines.empty() && msg.steps_summary.empty() && !msg.needs_companion) {
                return false;
            }
            bool updated = false;
            for (auto &existing : view.messages) {
                if (existing.id == msg.id) {
                    existing = msg;
                    updated = true;
                    break;
                }
            }
            if (!updated) {
                view.messages.push_back(std::move(msg));
                if (view.messages.size() > 120) {
                    view.messages.erase(view.messages.begin());
                }
            }
            if (msg.role == "bot") {
                view.live_progress_text.clear();
            }
            view.content_revision++;
            return true;
        }
        needs_resync = true;
        return false;
    }
    if (type == "run.waiting_input") {
        view.run_status = "waiting_input";
        view.live_activity_text.clear();
        needs_resync = true;
        view.content_revision++;
        return true;
    }
    if (type == "run.completed") {
        view.run_status = "completed";
        view.live_progress_text.clear();
        view.live_activity_text.clear();
        needs_resync = true;
        view.content_revision++;
        return true;
    }
    if (type == "run.failed") {
        view.run_status = "failed";
        view.run_error = json_str(payload, "error", "Run failed");
        view.run_retryable = json_bool(payload, "retryable", true);
        view.live_progress_text.clear();
        view.live_activity_text.clear();
        needs_resync = true;
        view.content_revision++;
        return true;
    }
    if (type == "run.cancelled") {
        view.run_status = "cancelled";
        view.live_progress_text.clear();
        view.live_activity_text.clear();
        needs_resync = true;
        view.content_revision++;
        return true;
    }
    if (type == "thread.cleared") {
        view.messages.clear();
        view.older_cursor = -1;
        view.live_progress_text.clear();
        view.live_activity_text.clear();
        view.content_revision++;
        return true;
    }
    return false;
}

const AskPrompt *find_pending_ask(const ThreadView &view) {
    for (auto it = view.messages.rbegin(); it != view.messages.rend(); ++it) {
        for (auto ait = it->asks.rbegin(); ait != it->asks.rend(); ++ait) {
            if (!ait->answered) return &(*ait);
        }
    }
    return nullptr;
}

SseParser::SseParser(size_t max_frame_bytes) : max_frame_bytes_(max_frame_bytes) {}

void SseParser::reset() {
    buffer_.clear();
    overflow_ = false;
}

void SseParser::flush_frame(const EventCallback &on_event) {
    if (buffer_.empty()) return;
    std::string data_payload;
    size_t pos = 0;
    while (pos < buffer_.size()) {
        size_t nl = buffer_.find('\n', pos);
        std::string line = (nl == std::string::npos)
                               ? buffer_.substr(pos)
                               : buffer_.substr(pos, nl - pos);
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (line.rfind("data:", 0) == 0) {
            size_t start = 5;
            if (start < line.size() && line[start] == ' ') ++start;
            if (!data_payload.empty()) data_payload.push_back('\n');
            data_payload.append(line, start, line.size() - start);
        }
        if (nl == std::string::npos) break;
        pos = nl + 1;
    }
    buffer_.clear();

    std::string trimmed = trim(data_payload);
    if (trimmed.empty() || trimmed == "[DONE]") return;
    try {
        auto parsed = nlohmann::json::parse(trimmed);
        const nlohmann::json *ev = &parsed;
        if (parsed.is_object() && parsed.contains("json") && parsed["json"].is_object()) {
            ev = &parsed["json"];
        }
        if (ev->is_object()) {
            std::string type = json_str(*ev, "type");
            if (!type.empty() && type != "heartbeat" && on_event) {
                on_event(*ev);
            }
        }
    } catch (...) {
    }
}

bool SseParser::feed(const char *data, size_t len, const EventCallback &on_event) {
    if (overflow_) return false;
    for (size_t i = 0; i < len; ++i) {
        if (buffer_.size() >= max_frame_bytes_) {
            overflow_ = true;
            buffer_.clear();
            return false;
        }
        buffer_.push_back(data[i]);
        size_t sz = buffer_.size();
        bool end = (sz >= 2 && buffer_[sz - 1] == '\n' && buffer_[sz - 2] == '\n');
        if (!end && sz >= 4) {
            end = (buffer_[sz - 4] == '\r' && buffer_[sz - 3] == '\n' &&
                   buffer_[sz - 2] == '\r' && buffer_[sz - 1] == '\n');
        }
        if (end) {
            flush_frame(on_event);
        }
    }
    return true;
}

std::string base64_encode(const uint8_t *data, size_t len) {
    static const char kTable[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    if (!data || len == 0) return {};
    std::string out;
    out.reserve(((len + 2u) / 3u) * 4u);
    size_t i = 0;
    while (i + 3u <= len) {
        uint32_t n = (static_cast<uint32_t>(data[i]) << 16) |
                     (static_cast<uint32_t>(data[i + 1]) << 8) |
                     static_cast<uint32_t>(data[i + 2]);
        out.push_back(kTable[(n >> 18) & 0x3Fu]);
        out.push_back(kTable[(n >> 12) & 0x3Fu]);
        out.push_back(kTable[(n >> 6) & 0x3Fu]);
        out.push_back(kTable[n & 0x3Fu]);
        i += 3u;
    }
    size_t rem = len - i;
    if (rem == 1u) {
        uint32_t n = static_cast<uint32_t>(data[i]) << 16;
        out.push_back(kTable[(n >> 18) & 0x3Fu]);
        out.push_back(kTable[(n >> 12) & 0x3Fu]);
        out.push_back('=');
        out.push_back('=');
    } else if (rem == 2u) {
        uint32_t n = (static_cast<uint32_t>(data[i]) << 16) |
                     (static_cast<uint32_t>(data[i + 1]) << 8);
        out.push_back(kTable[(n >> 18) & 0x3Fu]);
        out.push_back(kTable[(n >> 12) & 0x3Fu]);
        out.push_back(kTable[(n >> 6) & 0x3Fu]);
        out.push_back('=');
    }
    return out;
}

bool base64_decode(const std::string &b64, std::string &out_bytes) {
    out_bytes.clear();
    out_bytes.reserve((b64.size() * 3u) / 4u);
    int val = 0;
    int valb = -8;
    for (unsigned char c : b64) {
        if (std::isspace(c)) continue;
        if (c == '=') break;
        int d = -1;
        if (c >= 'A' && c <= 'Z') d = c - 'A';
        else if (c >= 'a' && c <= 'z') d = c - 'a' + 26;
        else if (c >= '0' && c <= '9') d = c - '0' + 52;
        else if (c == '+' || c == '-') d = 62;
        else if (c == '/' || c == '_') d = 63;
        else return false;
        val = (val << 6) + d;
        valb += 6;
        if (valb >= 0) {
            out_bytes.push_back(static_cast<char>((val >> valb) & 0xFF));
            valb -= 8;
        }
    }
    return true;
}

bool parse_voice_status(const nlohmann::json &data, VoiceStatus &out_status) {
    if (!data.is_object()) return false;
    out_status.checked = true;
    out_status.configured = json_bool(data, "configured", false);
    out_status.ready = json_bool(data, "ready", false);
    out_status.transcribe = json_bool(data, "transcribe", false);
    out_status.provider = json_str(data, "provider");
    out_status.voice_id = json_str(data, "voiceId");
    return true;
}

bool parse_voice_prepare(const nlohmann::json &data, bool &out_ready, std::vector<std::string> &out_utterances) {
    out_ready = false;
    out_utterances.clear();
    if (!data.is_object()) return false;
    out_ready = json_bool(data, "ready", false);
    if (data.contains("utterances") && data["utterances"].is_array()) {
        for (const auto &u : data["utterances"]) {
            if (u.is_string()) {
                std::string s = trim(u.get<std::string>());
                if (!s.empty()) out_utterances.push_back(std::move(s));
            }
        }
    }
    return true;
}

namespace {

size_t utf8_char_count(const std::string &s) {
    size_t n = 0;
    for (unsigned char c : s) {
        if ((c & 0xC0u) != 0x80u) ++n;
    }
    return n;
}

bool ends_with_str(const std::string &s, const char *suffix) {
    size_t slen = std::strlen(suffix);
    return s.size() >= slen && s.compare(s.size() - slen, slen, suffix) == 0;
}

bool starts_with_non_ascii(const std::string &s) {
    return !s.empty() && (static_cast<unsigned char>(s.front()) >= 0x80u);
}

bool ends_with_non_ascii(const std::string &s) {
    return !s.empty() && (static_cast<unsigned char>(s.back()) >= 0x80u);
}

bool is_latin_abbrev(const std::string &line, size_t dot_pos) {
    if (dot_pos == 0) return false;
    char prev = line[dot_pos - 1];
    if (std::isdigit(static_cast<unsigned char>(prev)) || prev == '.') return true;
    size_t ws = dot_pos;
    while (ws > 0 && (std::isalpha(static_cast<unsigned char>(line[ws - 1])) || line[ws - 1] == '.')) {
        --ws;
    }
    std::string w;
    for (size_t i = ws; i < dot_pos; ++i) {
        w.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(line[i]))));
    }
    static const char *kAbbrevs[] = {
        "mr", "mrs", "ms", "dr", "prof", "sr", "jr", "st", "vs", "etc",
        "eg", "ie", "e.g", "i.e", "approx", "no", "vol", "fig", "inc", "ltd", "co"
    };
    for (const char *ab : kAbbrevs) {
        if (w == ab) return true;
    }
    return false;
}

bool is_cjk_sentence_end(const std::string &line, size_t i, size_t &adv) {
    static const char *kEnds[] = {"。", "！", "？", "｡", "…"};
    for (const char *p : kEnds) {
        size_t l = std::strlen(p);
        if (i + l <= line.size() && line.compare(i, l, p) == 0) {
            adv = l;
            return true;
        }
    }
    return false;
}

bool is_clause_delim(const std::string &line, size_t i, size_t &adv) {
    static const char *kDelims[] = {"，", "；", "：", "、"};
    for (const char *p : kDelims) {
        size_t l = std::strlen(p);
        if (i + l <= line.size() && line.compare(i, l, p) == 0) {
            adv = l;
            return true;
        }
    }
    if (i < line.size() && (line[i] == ',' || line[i] == ';' || line[i] == ':')) {
        bool prev_digit = (i > 0 && std::isdigit(static_cast<unsigned char>(line[i - 1])));
        bool at_end = (i + 1 >= line.size());
        if (at_end) {
            if (prev_digit) return false;
            adv = 1;
            return true;
        }
        unsigned char next = static_cast<unsigned char>(line[i + 1]);
        if (prev_digit && std::isdigit(next)) return false;
        if (std::isspace(next) || next >= 0x80u) {
            adv = 1;
            return true;
        }
    }
    return false;
}

bool is_closing_quote(const std::string &line, size_t i, size_t &adv) {
    if (i < line.size() && (line[i] == '"' || line[i] == '\'' || line[i] == ')' || line[i] == ']')) {
        adv = 1;
        return true;
    }
    static const char *kClose[] = {"”", "’", "」", "』", "）", "》", "】"};
    for (const char *p : kClose) {
        size_t l = std::strlen(p);
        if (i + l <= line.size() && line.compare(i, l, p) == 0) {
            adv = l;
            return true;
        }
    }
    return false;
}

std::string strip_trailing_closing_quotes(std::string s) {
    static const char *kClose[] = {"”", "’", "」", "』", "）", "》", "】", "\"", "'", ")", "]"};
    bool stripped = true;
    while (stripped && !s.empty()) {
        stripped = false;
        for (const char *p : kClose) {
            size_t l = std::strlen(p);
            if (s.size() >= l && s.compare(s.size() - l, l, p) == 0) {
                s.erase(s.size() - l);
                stripped = true;
                break;
            }
        }
    }
    return s;
}

std::vector<std::string> split_long_utterance(const std::string &text, size_t max_chars) {
    std::vector<std::string> out;
    std::string rest = trim(text);
    while (utf8_char_count(rest) > max_chars) {
        // Walk up to max_chars UTF-8 codepoints, remembering last clause/space break
        size_t pos = 0;
        size_t chars = 0;
        size_t last_break = 0;
        size_t break_chars = 0;
        while (pos < rest.size() && chars < max_chars) {
            size_t adv = 0;
            if (is_clause_delim(rest, pos, adv)) {
                last_break = pos + adv;
                break_chars = chars + 1;
                pos += adv;
                chars++;
                continue;
            }
            unsigned char c = static_cast<unsigned char>(rest[pos]);
            size_t step = (c < 0x80u) ? 1u : ((c & 0xE0u) == 0xC0u ? 2u : ((c & 0xF0u) == 0xE0u ? 3u : 4u));
            if (pos + step > rest.size()) step = rest.size() - pos;
            if (c == ' ') {
                last_break = pos + 1;
                break_chars = chars + 1;
            }
            pos += step;
            chars++;
        }
        size_t cut = (last_break > 0 && break_chars >= max_chars / 3u) ? last_break : pos;
        std::string head = trim(rest.substr(0, cut));
        if (!head.empty()) out.push_back(std::move(head));
        rest = trim(rest.substr(cut));
    }
    if (!rest.empty()) out.push_back(std::move(rest));
    return out;
}

}  // namespace

std::string speakable_text(const std::string &raw) {
    if (raw.empty()) return {};
    std::string out;
    out.reserve(raw.size());
    std::istringstream iss(raw);
    std::string line;
    bool in_fence = false;
    while (std::getline(iss, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        std::string tr = trim(line);
        if (tr.rfind("```", 0) == 0 || tr.rfind("~~~", 0) == 0) {
            in_fence = !in_fence;
            continue;
        }
        if (in_fence || tr.empty()) continue;

        // Skip markdown table divider lines like |---|---|
        bool table_sep = (tr.find('|') != std::string::npos);
        if (table_sep) {
            for (char ch : tr) {
                if (ch != '|' && ch != '-' && ch != ':' && !std::isspace(static_cast<unsigned char>(ch))) {
                    table_sep = false;
                    break;
                }
            }
            if (table_sep) continue;
        }

        // Strip headings / list bullets / blockquotes
        size_t i = 0;
        while (i < tr.size() && tr[i] == '#') ++i;
        if (i > 0 && i <= 6 && i < tr.size() && tr[i] == ' ') tr = trim(tr.substr(i + 1));
        if (tr.rfind("- ", 0) == 0 || tr.rfind("* ", 0) == 0 || tr.rfind("+ ", 0) == 0) {
            tr = trim(tr.substr(2));
        } else if (tr.rfind("> ", 0) == 0) {
            tr = trim(tr.substr(2));
        } else {
            size_t d = 0;
            while (d < tr.size() && std::isdigit(static_cast<unsigned char>(tr[d]))) ++d;
            if (d > 0 && d + 1 < tr.size() && (tr[d] == '.' || tr[d] == ')') && tr[d + 1] == ' ') {
                tr = trim(tr.substr(d + 2));
            }
        }

        // Clean inline markdown: strip ![alt](url), keep [label](url) label, strip raw URLs, **, __, ~~, backticks
        std::string cleaned;
        cleaned.reserve(tr.size());
        for (size_t k = 0; k < tr.size(); ++k) {
            if (tr[k] == '!' && k + 1 < tr.size() && tr[k + 1] == '[') {
                size_t cb = tr.find(']', k + 2);
                if (cb != std::string::npos && cb + 1 < tr.size() && tr[cb + 1] == '(') {
                    size_t cp = tr.find(')', cb + 2);
                    if (cp != std::string::npos) {
                        cleaned.push_back(' ');
                        k = cp;
                        continue;
                    }
                }
            }
            if (tr[k] == '[') {
                size_t cb = tr.find(']', k + 1);
                if (cb != std::string::npos && cb + 1 < tr.size() && tr[cb + 1] == '(') {
                    size_t cp = tr.find(')', cb + 2);
                    if (cp != std::string::npos) {
                        cleaned.append(tr, k + 1, cb - k - 1);
                        k = cp;
                        continue;
                    }
                }
            }
            if (tr.compare(k, 7, "http://") == 0 || tr.compare(k, 8, "https://") == 0) {
                while (k < tr.size() && !std::isspace(static_cast<unsigned char>(tr[k])) && tr[k] != '>' && tr[k] != ')') {
                    ++k;
                }
                if (k < tr.size() && tr[k] != '>') --k;
                cleaned.push_back(' ');
                continue;
            }
            if (tr[k] == '`') {
                size_t end_bt = tr.find('`', k + 1);
                if (end_bt != std::string::npos) {
                    size_t inner_len = end_bt - k - 1;
                    if (inner_len <= 40) {
                        cleaned.append(tr, k + 1, inner_len);
                    } else {
                        cleaned.push_back(' ');
                    }
                    k = end_bt;
                    continue;
                }
            }
            if (k + 1 < tr.size() &&
                ((tr[k] == '*' && tr[k + 1] == '*') ||
                 (tr[k] == '_' && tr[k + 1] == '_') ||
                 (tr[k] == '~' && tr[k + 1] == '~'))) {
                ++k;
                continue;
            }
            cleaned.push_back(tr[k]);
        }

        // Collapse spaces within the line
        std::string collapsed;
        collapsed.reserve(cleaned.size());
        bool prev_sp = false;
        for (char ch : cleaned) {
            if (ch == ' ' || ch == '\t') {
                if (!prev_sp && !collapsed.empty()) collapsed.push_back(' ');
                prev_sp = true;
            } else {
                collapsed.push_back(ch);
                prev_sp = false;
            }
        }
        collapsed = trim(collapsed);
        if (!collapsed.empty()) {
            if (!out.empty()) out.push_back('\n');
            out += collapsed;
        }
    }
    return trim(out);
}

std::string sentence_key(const std::string &sentence) {
    std::string key;
    key.reserve(sentence.size());
    for (size_t i = 0; i < sentence.size();) {
        unsigned char c = static_cast<unsigned char>(sentence[i]);
        if (c < 0x80u) {
            if (std::isalnum(c)) {
                key.push_back(static_cast<char>(std::tolower(c)));
            }
            ++i;
        } else {
            size_t step = ((c & 0xE0u) == 0xC0u) ? 2u : (((c & 0xF0u) == 0xE0u) ? 3u : 4u);
            if (i + step > sentence.size()) step = sentence.size() - i;
            // Skip common UTF-8 CJK punctuation (U+3000..U+303F and U+FF00..U+FFEF)
            bool skip = false;
            if (step == 3u) {
                uint32_t cp = ((c & 0x0Fu) << 12) |
                              ((static_cast<unsigned char>(sentence[i + 1]) & 0x3Fu) << 6) |
                              (static_cast<unsigned char>(sentence[i + 2]) & 0x3Fu);
                if ((cp >= 0x2000u && cp <= 0x206Fu) ||
                    (cp >= 0x3000u && cp <= 0x303Fu) ||
                    (cp >= 0xFF00u && cp <= 0xFF0Fu) ||
                    (cp >= 0xFF1Au && cp <= 0xFF20u) ||
                    (cp >= 0xFF3Bu && cp <= 0xFF40u) ||
                    (cp >= 0xFF5Bu && cp <= 0xFF65u)) {
                    skip = true;
                }
            }
            if (!skip) key.append(sentence, i, step);
            i += step;
        }
    }
    return key;
}

std::vector<std::string> split_sentences(const std::string &raw, bool allow_first_clause) {
    std::string cleaned = speakable_text(raw);
    std::vector<std::string> pieces;
    if (cleaned.empty()) return pieces;

    std::istringstream iss(cleaned);
    std::string line;
    while (std::getline(iss, line)) {
        line = trim(line);
        if (line.empty()) continue;
        size_t start = 0;
        size_t i = 0;
        while (i < line.size()) {
            size_t adv = 0;
            bool boundary = false;
            if (is_cjk_sentence_end(line, i, adv)) {
                while (i < line.size() && is_cjk_sentence_end(line, i, adv)) i += adv;
                size_t qadv = 0;
                while (i < line.size() && is_closing_quote(line, i, qadv)) i += qadv;
                boundary = true;
            } else if (line[i] == '.' || line[i] == '!' || line[i] == '?') {
                bool is_dot = (line[i] == '.');
                size_t end_p = i + 1;
                if (!is_dot) {
                    while (end_p < line.size() && (line[end_p] == '!' || line[end_p] == '?')) ++end_p;
                }
                size_t qadv = 0;
                while (end_p < line.size() && is_closing_quote(line, end_p, qadv)) end_p += qadv;
                bool followed_ok = (end_p >= line.size() ||
                                    std::isspace(static_cast<unsigned char>(line[end_p])) ||
                                    static_cast<unsigned char>(line[end_p]) >= 0x80u);
                if (followed_ok && (!is_dot || !is_latin_abbrev(line, i))) {
                    i = end_p;
                    boundary = true;
                } else {
                    ++i;
                }
            } else {
                unsigned char c = static_cast<unsigned char>(line[i]);
                size_t step = (c < 0x80u) ? 1u : ((c & 0xE0u) == 0xC0u ? 2u : ((c & 0xF0u) == 0xE0u ? 3u : 4u));
                i += std::min(step, line.size() - i);
            }
            if (boundary) {
                std::string seg = trim(line.substr(start, i - start));
                if (!seg.empty() && !sentence_key(seg).empty()) {
                    pieces.push_back(std::move(seg));
                }
                while (i < line.size() && std::isspace(static_cast<unsigned char>(line[i]))) ++i;
                start = i;
            }
        }
        if (start < line.size()) {
            std::string seg = trim(line.substr(start));
            if (!seg.empty() && !sentence_key(seg).empty()) {
                pieces.push_back(std::move(seg));
            }
        }
    }

    if (allow_first_clause && pieces.size() == 1u && utf8_char_count(pieces[0]) >= 10u) {
        const std::string &first = pieces[0];
        size_t pos = 0;
        size_t chars = 0;
        while (pos < first.size()) {
            size_t adv = 0;
            if (chars >= 6u && is_clause_delim(first, pos, adv)) {
                std::string head = trim(first.substr(0, pos + adv));
                std::string tail = trim(first.substr(pos + adv));
                if (!sentence_key(head).empty()) {
                    std::vector<std::string> res;
                    res.push_back(std::move(head));
                    if (!sentence_key(tail).empty()) res.push_back(std::move(tail));
                    return res;
                }
                break;
            }
            unsigned char c = static_cast<unsigned char>(first[pos]);
            size_t step = (c < 0x80u) ? 1u : ((c & 0xE0u) == 0xC0u ? 2u : ((c & 0xF0u) == 0xE0u ? 3u : 4u));
            pos += std::min(step, first.size() - pos);
            chars++;
        }
    }
    return pieces;
}

std::vector<std::string> split_utterances(const std::string &raw, size_t min_chars, size_t max_chars) {
    auto rough = split_sentences(raw, false);
    std::vector<std::string> out;
    for (const auto &piece : rough) {
        std::vector<std::string> parts =
            (utf8_char_count(piece) <= max_chars) ? std::vector<std::string>{piece}
                                                  : split_long_utterance(piece, max_chars);
        for (size_t idx = 0; idx < parts.size(); ++idx) {
            const std::string &part = parts[idx];
            if (idx == 0 && !out.empty() &&
                (utf8_char_count(out.back()) < min_chars || utf8_char_count(part) < min_chars) &&
                utf8_char_count(out.back()) + 1u + utf8_char_count(part) <= max_chars) {
                bool no_sp = ends_with_non_ascii(out.back()) || starts_with_non_ascii(part);
                out.back() += (no_sp ? "" : " ") + part;
            } else {
                out.push_back(part);
            }
        }
    }
    return out;
}

void StreamingReplySpeaker::reset() {
    run_id_.clear();
    said_keys_.clear();
    said_chars_ = 0;
    held_ = false;
    first_emitted_ = false;
    first_clause_text_.clear();
}

void StreamingReplySpeaker::seal() {
    held_ = true;
}

void StreamingReplySpeaker::ensure_run(const std::string &run_id) {
    std::string key = run_id.empty() ? "__live__" : run_id;
    if (run_id_ != key) {
        run_id_ = key;
        said_keys_.clear();
        said_chars_ = 0;
        held_ = false;
        first_emitted_ = false;
        first_clause_text_.clear();
    }
}

std::vector<std::string> StreamingReplySpeaker::apply_first_clause_split(
    const std::vector<std::string> &sentences, const std::string &clause) {
    if (clause.empty() || sentences.empty()) return sentences;
    const std::string &s0 = sentences[0];
    if (s0.size() > clause.size() && s0.compare(0, clause.size(), clause) == 0) {
        std::string rem = trim(s0.substr(clause.size()));
        std::vector<std::string> out;
        out.push_back(clause);
        if (!sentence_key(rem).empty()) out.push_back(std::move(rem));
        for (size_t i = 1; i < sentences.size(); ++i) out.push_back(sentences[i]);
        return out;
    }
    return sentences;
}

size_t StreamingReplySpeaker::agreed_prefix(const std::vector<std::string> &keys,
                                            const std::vector<std::string> &said) {
    size_t n = 0;
    size_t limit = std::min(keys.size(), said.size());
    while (n < limit && keys[n] == said[n]) ++n;
    return n;
}

std::vector<std::string> StreamingReplySpeaker::take_streaming(const std::string &run_id,
                                                               const std::string &live_text) {
    ensure_run(run_id);
    std::vector<std::string> fresh;
    if (held_ || live_text.empty()) return fresh;

    // Never emit while inside an unclosed ``` code fence
    size_t fence_cnt = 0;
    size_t pos = 0;
    while ((pos = live_text.find("```", pos)) != std::string::npos) {
        fence_cnt++;
        pos += 3;
    }
    if ((fence_cnt % 2u) == 1u) return fresh;

    std::string stripped = live_text;
    while (!stripped.empty() && (stripped.back() == ' ' || stripped.back() == '\t' || stripped.back() == '\r')) {
        stripped.pop_back();
    }
    std::string base = strip_trailing_closing_quotes(stripped);
    bool ends_hard = !stripped.empty() && (stripped.back() == '\n');
    if (!ends_hard && !base.empty()) {
        if (base.back() == '!' || base.back() == '?' ||
            ends_with_str(base, "。") || ends_with_str(base, "！") ||
            ends_with_str(base, "？") || ends_with_str(base, "｡") ||
            ends_with_str(base, "…")) {
            ends_hard = true;
        } else if (base.back() == '.' && !is_latin_abbrev(base, base.size() - 1u)) {
            ends_hard = true;
        }
    }
    bool allow_clause = !first_emitted_ && !ends_hard;
    auto all_sents = split_sentences(live_text, allow_clause);
    if (all_sents.empty()) return fresh;
    if (!first_clause_text_.empty()) {
        all_sents = apply_first_clause_split(all_sents, first_clause_text_);
    }

    bool ends_clause_delim = false;
    if (!stripped.empty()) {
        if (ends_with_str(stripped, "，") || ends_with_str(stripped, "；") ||
            ends_with_str(stripped, "：") || ends_with_str(stripped, "、")) {
            ends_clause_delim = true;
        } else if (stripped.back() == ',' || stripped.back() == ';' || stripped.back() == ':') {
            bool prev_digit = (stripped.size() >= 2u &&
                               std::isdigit(static_cast<unsigned char>(stripped[stripped.size() - 2u])));
            ends_clause_delim = !prev_digit;
        }
    }
    bool ends_first_clause = allow_clause && all_sents.size() == 1u &&
                             utf8_char_count(all_sents[0]) >= 10u && ends_clause_delim;
    size_t settled_count = (ends_hard || ends_first_clause) ? all_sents.size() : (all_sents.size() - 1u);
    if (settled_count == 0) return fresh;

    bool used_clause = allow_clause &&
                       (ends_first_clause ||
                        (all_sents.size() == 2u &&
                         (ends_with_str(all_sents[0], "，") || ends_with_str(all_sents[0], "；") ||
                          ends_with_str(all_sents[0], "：") || ends_with_str(all_sents[0], "、") ||
                          all_sents[0].back() == ',' || all_sents[0].back() == ';' ||
                          all_sents[0].back() == ':')));

    std::vector<std::string> keys;
    keys.reserve(settled_count);
    for (size_t i = 0; i < settled_count; ++i) keys.push_back(sentence_key(all_sents[i]));

    size_t kept = agreed_prefix(keys, said_keys_);
    if (kept < said_keys_.size() && kept < keys.size()) {
        said_keys_.resize(kept);
    }
    for (size_t i = said_keys_.size(); i < settled_count; ++i) {
        size_t slen = utf8_char_count(all_sents[i]);
        if (said_chars_ + slen > max_stream_chars_) {
            held_ = true;
            break;
        }
        said_chars_ += slen;
        said_keys_.push_back(keys[i]);
        if (!first_emitted_ && used_clause && fresh.empty()) {
            first_clause_text_ = all_sents[i];
        }
        first_emitted_ = true;
        fresh.push_back(all_sents[i]);
    }
    return fresh;
}

std::vector<std::string> StreamingReplySpeaker::take_final(const std::string &run_id,
                                                           const std::string &final_text) {
    std::string key = run_id.empty() ? "__live__" : run_id;
    bool same_run = (run_id_ == key) && !said_keys_.empty();
    bool was_held = held_ && (run_id_ == key);
    std::vector<std::string> said = same_run ? said_keys_ : std::vector<std::string>{};
    std::string first_clause = same_run ? first_clause_text_ : std::string{};
    reset();

    if ((was_held && same_run) || final_text.empty()) return {};
    if (said.empty()) return split_utterances(final_text);

    auto sentences = apply_first_clause_split(split_sentences(final_text, false), first_clause);
    if (sentences.empty()) return {};
    std::vector<std::string> keys;
    keys.reserve(sentences.size());
    for (const auto &s : sentences) keys.push_back(sentence_key(s));

    size_t idx = 0;
    size_t matched = 0;
    while (idx < keys.size() && matched < said.size()) {
        const std::string &k = keys[idx];
        const std::string &sk = said[matched];
        if (k == sk ||
            (k.size() >= sk.size() && k.compare(0, sk.size(), sk) == 0) ||
            (sk.size() >= k.size() && sk.compare(0, k.size(), k) == 0)) {
            ++idx;
            ++matched;
        } else if (idx + 1 < keys.size() && keys[idx + 1] == sk) {
            ++idx;
        } else if (matched + 1 < said.size() && k == said[matched + 1]) {
            ++matched;
        } else {
            break;
        }
    }
    if (idx >= sentences.size()) return {};
    std::string joined;
    for (size_t i = idx; i < sentences.size(); ++i) {
        if (!joined.empty()) joined.push_back(' ');
        joined += sentences[i];
    }
    return split_utterances(joined);
}

std::string extract_speakable_text(const ChatMessage &msg) {
    std::string out = speakable_text(msg.text);
    if (out.empty()) {
        for (const auto &cl : msg.card_lines) {
            std::string line = cl.key.empty() ? cl.value : (cl.key + ": " + cl.value);
            if (!line.empty()) {
                if (!out.empty()) out += ". ";
                out += line;
            }
        }
    }
    for (const auto &ask : msg.asks) {
        if (!ask.answered) {
            std::string q = !ask.question.empty() ? ask.question : ask.title;
            if (!q.empty()) {
                if (!out.empty()) out += ". ";
                out += q;
            }
        }
    }
    return trim(out);
}

}  // namespace rakazo
