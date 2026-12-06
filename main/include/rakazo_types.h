#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace rakazo {

enum class ConnectionPhase {
    Unconfigured,
    Disconnected,
    Connecting,
    Ready,
    AuthRequired,
    Error,
};

struct ServerCapabilities {
    bool checked = false;
    bool healthy = false;
    std::string version;
    bool password_auth = true;
    bool email_code = false;
    bool registration_open = false;
    std::string demo_email;
    std::string demo_password;
};

struct VoiceStatus {
    bool checked = false;
    bool configured = false;
    bool ready = false;       // Server TTS synthesis ready
    bool transcribe = false;  // Server STT transcription ready
    std::string provider;
    std::string voice_id;
};

struct UserProfile {
    std::string user_id;
    std::string email;
    std::string name;
    std::string space_id;
    std::string default_provider;
    std::string default_model;
    bool needs_model = false;
    int stream_replies_pref = -1;  // -1 unknown, 0 false, 1 true
};

struct Organization {
    std::string id;
    std::string name;
    std::string default_space_id;
    std::vector<std::string> space_ids;
};

struct SpaceInfo {
    std::string id;
    std::string name;
    std::string organization_id;
    bool is_default = false;
    bool shared = false;
    int bot_count = 0;
    int group_count = 0;
    int unread_count = 0;
};

struct ChatItem {
    std::string id;
    std::string space_id;
    std::string name;
    std::string description;
    std::string color;
    std::string preview;
    std::string thread_id;
    std::string status;        // "idle", "queued", "leased", "running", "waiting_input", "failed", ...
    std::string thread_status;
    std::string updated_at;
    bool is_group = false;
    bool pinned = false;
    bool unread = false;
    int member_count = 0;
};

struct AskAction {
    std::string id;
    std::string label;
    std::string letter;
};

struct AskPrompt {
    std::string message_id;
    std::string run_id;
    std::string kind;  // "ask", "choice", "tool_question"
    std::string title;
    std::string question;
    std::string summary;
    std::string approval_effect_id;
    std::string input_type;  // "", "secret", "text", ...
    bool answered = false;
    std::string answer_label;
    std::vector<AskAction> actions;
};

struct CardLine {
    std::string key;
    std::string value;
};

struct AttachmentInfo {
    std::string kind;  // "image" or "file"
    std::string artifact_id;
    std::string name;
    std::string mime_type;
};

struct ChatMessage {
    std::string id;
    std::string thread_id;
    std::string run_id;
    std::string role;  // "user", "bot", "system"
    std::string author_name;
    std::string text;
    std::string steps_summary;
    std::vector<std::string> steps_items;
    std::vector<CardLine> card_lines;
    std::vector<AttachmentInfo> attachments;
    std::vector<AskPrompt> asks;
    int64_t seq = 0;
    std::string created_at;
    bool needs_companion = false;
};

struct ActiveRunInfo {
    std::string run_id;
    std::string bot_id;
    std::string bot_name;
    std::string group_id;
    std::string group_name;
    std::string thread_id;
    std::string status;
    std::string trigger;
    std::string prompt_snippet;
    std::string error;
    bool retryable = false;
    std::string updated_at;
};

struct ThreadView {
    std::string space_id;
    std::string chat_id;
    std::string chat_name;
    std::string chat_color;
    bool is_group = false;
    std::string thread_id;
    int64_t cursor = -1;
    int64_t older_cursor = -1;
    bool loaded = false;
    bool loading_older = false;
    std::vector<ChatMessage> messages;
    std::string run_id;
    std::string run_status;  // "", "queued", "leased", "running", "waiting_input", "completed", "failed", "cancelled"
    std::string run_error;
    bool run_retryable = false;
    std::string live_progress_text;
    std::string live_activity_text;
    uint32_t content_revision = 0;

    bool is_running() const {
        return run_status == "queued" || run_status == "leased" || run_status == "running";
    }
    bool is_waiting_input() const {
        return run_status == "waiting_input" || run_status == "waiting_takeover";
    }
    bool is_failed() const {
        return run_status == "failed";
    }
};

struct RoutineInfo {
    std::string id;
    std::string bot_id;
    std::string name;
    std::string prompt;
    std::string crons;
    std::string timezone;
    bool active = false;
    bool notify = false;
    std::string last_run_at;
    std::string next_run_at;
};

struct AlertBanner {
    uint64_t seq = 0;
    std::string kind;  // "completion", "failure", "help", "takeover", "info"
    std::string title;
    std::string body;
    std::string space_id;
    std::string bot_id;
    std::string group_id;
    std::string thread_id;
};

struct ClientConfig {
    std::string server_url;
    std::string email;
    std::string bearer_token;
    std::string space_id;
    std::string chat_id;
    bool chat_is_group = false;
    std::string language = "auto";  // "auto", "zh-CN", "en", "ja"
    bool auto_mark_read = true;
    bool auto_speak = true;         // Auto-speak new bot replies when server TTS is ready
    bool voice_vad_auto_stop = true;   // Smart VAD silence auto-endpointing for streaming STT
    bool voice_continuous = false;     // Hands-free continuous conversation loop
    std::string mic_source = "AMIC";  // "AMIC" (onboard ES8389 analog mic) or "DMIC"
    // Chat display & host computer bridge settings (all ON by default)
    bool stream_replies = true;
    bool show_tool_activity = true;
    bool load_remote_images = true;
    bool auto_allow_computer = true;
    bool sync_camera_skill = true;  // Auto-sync standalone Kandao Focus skill to Rakazo & local workspace
    // Paired Rakazo User Device credentials (stored with 0600 permissions)
    std::string device_id;
    std::string device_token;
    std::string device_user_id;
    std::string device_server_url;
    std::string device_name;
};

struct ImageCacheEntry {
    std::string status;  // "loading", "ready", "error"
    std::string bytes;
    std::string error;
};

struct ClientSnapshot {
    uint64_t revision = 0;
    ConnectionPhase phase = ConnectionPhase::Unconfigured;
    bool busy = false;
    bool sse_thread_connected = false;
    bool sse_notify_connected = false;
    std::string status_message;
    std::string error_message;
    bool otp_sent = false;

    ServerCapabilities capabilities;
    VoiceStatus voice;
    UserProfile me;
    std::string active_org_id;
    std::string active_space_id;
    std::vector<Organization> organizations;
    std::vector<SpaceInfo> spaces;
    std::vector<ChatItem> chats;
    std::vector<ActiveRunInfo> waiting_runs;

    ThreadView thread;
    std::string routines_bot_id;
    bool routines_loaded = false;
    std::vector<RoutineInfo> routines;

    AlertBanner latest_alert;
    bool pending_send_failed = false;
    std::string pending_send_text;

    // Voice input (STT) & output (TTS) live status
    bool voice_recording = false;
    bool voice_transcribing = false;
    uint64_t voice_record_started_ms = 0;
    std::string voice_partial_text;
    uint64_t voice_transcript_seq = 0;
    std::string voice_transcript_text;
    bool voice_preparing = false;
    bool voice_speaking = false;
    std::string voice_speaking_msg_id;
    std::string voice_speaking_caption;
    std::string voice_error;

    // Image cache & host computer bridge status
    uint64_t image_revision = 0;
    std::string device_bridge_status = "disabled";  // disabled|pairing|connecting|connected|error
    bool device_bridge_connected = false;
    int device_bridge_active_jobs = 0;
    std::string device_bridge_name;
    std::string device_bridge_id;
    std::string device_bridge_error;

    // Built-in standalone Kandao Focus camera skill sync status
    std::string camera_skill_status = "local";  // local|syncing|synced|error|disabled
    std::string camera_skill_version = "v2";
    std::string camera_skill_error;
};

}  // namespace rakazo
