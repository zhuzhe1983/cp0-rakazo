#pragma once

#include "rakazo_types.h"

#include <functional>
#include <map>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>

namespace rakazo {

void secure_wipe(std::string &s);

bool normalize_server_url(const std::string &input, std::string &out_url, std::string &out_error);
bool is_private_host(const std::string &host);
std::string url_decode_token(const std::string &encoded);
std::string extract_signed_token(const std::vector<std::pair<std::string, std::string>> &headers,
                                 const std::string &body_json);
struct MarkdownImageRef {
    std::string alt;
    std::string url;
};

std::string generate_client_nonce();
std::string base64_encode(const uint8_t *data, size_t len);
bool base64_decode(const std::string &b64, std::string &out_bytes);
bool is_safe_remote_image_url(const std::string &url);
std::vector<MarkdownImageRef> extract_markdown_images(const std::string &md);

uint32_t bot_color_hex(const std::string &color_name);
std::string format_markdown_compact(const std::string &md, bool strip_images = false);
std::string truncate_utf8(const std::string &s, size_t max_bytes);
std::string speakable_text(const std::string &raw);
std::string sentence_key(const std::string &sentence);
std::vector<std::string> split_sentences(const std::string &raw, bool allow_first_clause = false);
std::vector<std::string> split_utterances(const std::string &raw, size_t min_chars = 12, size_t max_chars = 240);
std::string extract_speakable_text(const ChatMessage &msg);

class StreamingReplySpeaker {
public:
    explicit StreamingReplySpeaker(size_t max_stream_chars = 1800) : max_stream_chars_(max_stream_chars) {}

    void reset();
    void seal();
    std::vector<std::string> take_streaming(const std::string &run_id, const std::string &live_text);
    std::vector<std::string> take_final(const std::string &run_id, const std::string &final_text);

private:
    void ensure_run(const std::string &run_id);
    static std::vector<std::string> apply_first_clause_split(const std::vector<std::string> &sentences,
                                                             const std::string &clause);
    static size_t agreed_prefix(const std::vector<std::string> &keys, const std::vector<std::string> &said);

    size_t max_stream_chars_ = 1800;
    std::string run_id_;
    std::vector<std::string> said_keys_;
    size_t said_chars_ = 0;
    bool held_ = false;
    bool first_emitted_ = false;
    std::string first_clause_text_;
};

nlohmann::json wrap_orpc_input(const nlohmann::json &input);
bool unwrap_orpc_response(const std::string &body, nlohmann::json &out_json, std::string &out_error);

bool parse_health_response(const std::string &body, std::string &out_version, std::string &out_error);
bool parse_auth_capabilities(const std::string &body, ServerCapabilities &out_caps);
bool parse_me_response(const nlohmann::json &data, UserProfile &out_me);
bool parse_organizations_response(const nlohmann::json &data,
                                  std::vector<Organization> &out_orgs,
                                  std::string &out_active_org);
bool parse_spaces_response(const nlohmann::json &data,
                           std::vector<SpaceInfo> &out_spaces,
                           std::vector<ChatItem> &out_chats,
                           std::string &out_current_space_id);
bool parse_chat_message(const nlohmann::json &msg_json, ChatMessage &out_msg);
bool parse_thread_snapshot(const nlohmann::json &data,
                           const std::string &space_id,
                           const std::string &chat_id,
                           bool is_group,
                           ThreadView &out_thread);
bool parse_older_messages(const nlohmann::json &data,
                          std::vector<ChatMessage> &out_messages,
                          int64_t &out_older_cursor);
bool parse_runs_list(const nlohmann::json &data, std::vector<ActiveRunInfo> &out_runs);
bool parse_routines_list(const nlohmann::json &data, std::vector<RoutineInfo> &out_routines);
bool parse_voice_status(const nlohmann::json &data, VoiceStatus &out_status);
bool parse_voice_prepare(const nlohmann::json &data, bool &out_ready, std::vector<std::string> &out_utterances);

// Apply a single ProductEvent JSON object from /rpc/threads/subscribe to ThreadView.
// Returns true if the event changed visible state; sets needs_resync=true if caller
// should follow up with a threads/get snapshot.
bool apply_thread_sse_event(ThreadView &view, const nlohmann::json &event, bool &needs_resync);

// Find the newest unanswered ask/choice/tool_question prompt in a thread, or nullptr.
const AskPrompt *find_pending_ask(const ThreadView &view);

class SseParser {
public:
    using EventCallback = std::function<void(const nlohmann::json &event)>;

    explicit SseParser(size_t max_frame_bytes = 256u * 1024u);
    bool feed(const char *data, size_t len, const EventCallback &on_event);
    void reset();
    bool overflowed() const { return overflow_; }

private:
    void flush_frame(const EventCallback &on_event);

    std::string buffer_;
    size_t max_frame_bytes_;
    bool overflow_ = false;
};

}  // namespace rakazo
