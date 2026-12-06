#include "rakazo_client.h"

#include "rakazo_config.h"
#include "rakazo_http.h"
#include "rakazo_kandao_skill.h"
#include "rakazo_protocol.h"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <fstream>
#include <nlohmann/json.hpp>
#include <sstream>
#include <sys/stat.h>

namespace rakazo {
namespace {

int64_t steady_now_ms() {
    using namespace std::chrono;
    return duration_cast<milliseconds>(steady_clock::now().time_since_epoch()).count();
}

size_t count_utf8_chars(const std::string &s) {
    size_t n = 0;
    for (unsigned char c : s) {
        if ((c & 0xC0u) != 0x80u) ++n;
    }
    return n;
}

std::string trace_preview(const std::string &raw, size_t max_chars = 28u) {
    std::string out;
    out.reserve(raw.size());
    size_t chars = 0;
    bool prev_sp = false;
    for (size_t i = 0; i < raw.size();) {
        unsigned char c = static_cast<unsigned char>(raw[i]);
        if (c == '\r' || c == '\n' || c == '\t' || c == ' ') {
            if (!out.empty() && !prev_sp) {
                out.push_back(' ');
                chars++;
                prev_sp = true;
            }
            ++i;
            continue;
        }
        prev_sp = false;
        size_t step = (c < 0x80u) ? 1u : ((c & 0xE0u) == 0xC0u ? 2u : ((c & 0xF0u) == 0xE0u ? 3u : 4u));
        if (i + step > raw.size()) step = raw.size() - i;
        if (chars >= max_chars) {
            out += "…";
            break;
        }
        if (step == 1u && (c == '"' || c == '\\')) {
            out.push_back('\'');
        } else {
            out.append(raw, i, step);
        }
        chars++;
        i += step;
    }
    return out;
}

std::string resolve_voice_trace_path() {
    const char *env = std::getenv("M5_RAKAZO_VOICE_TRACE_LOG");
    if (env && env[0]) {
        std::string v(env);
        if (v == "0" || v == "off" || v == "false" || v == "none") return {};
        return v;
    }
    const char *xdg = std::getenv("XDG_STATE_HOME");
    if (xdg && xdg[0]) {
        return std::string(xdg) + "/rakazo/voice-trace.log";
    }
    const char *home = std::getenv("HOME");
    if (home && home[0]) {
        return std::string(home) + "/.local/state/rakazo/voice-trace.log";
    }
    return "/tmp/rakazo-voice-trace.log";
}

void ensure_parent_dirs(const std::string &file_path) {
    size_t pos = 1;
    while ((pos = file_path.find('/', pos)) != std::string::npos) {
        std::string dir = file_path.substr(0, pos);
        if (!dir.empty()) ::mkdir(dir.c_str(), 0755);
        ++pos;
    }
}

std::string extract_api_error(const std::string &body, long status, const std::string &transport_err) {
    if (!transport_err.empty()) return transport_err;
    if (!body.empty()) {
        try {
            auto j = nlohmann::json::parse(body);
            if (j.is_object()) {
                if (j.contains("json") && j["json"].is_object() &&
                    j["json"].contains("message") && j["json"]["message"].is_string()) {
                    return j["json"]["message"].get<std::string>();
                }
                if (j.contains("message") && j["message"].is_string()) {
                    return j["message"].get<std::string>();
                }
                if (j.contains("error") && j["error"].is_string()) {
                    return j["error"].get<std::string>();
                }
            }
        } catch (...) {
        }
    }
    if (status == 401) return "Session expired or invalid credentials";
    if (status == 403) return "Access denied";
    if (status == 404) return "Endpoint not found";
    if (status == 426) return "Client update required";
    if (status > 0) return "HTTP " + std::to_string(status);
    return "Connection failed";
}

std::string accept_lang_header(const std::string &lang) {
    if (lang == "zh-CN") return "Accept-Language: zh-CN";
    if (lang == "ja") return "Accept-Language: ja";
    return "Accept-Language: en";
}

void sort_chats(std::vector<ChatItem> &chats) {
    std::stable_sort(chats.begin(), chats.end(), [](const ChatItem &a, const ChatItem &b) {
        bool a_wait = (a.status == "waiting_input" || a.thread_status == "waiting_input");
        bool b_wait = (b.status == "waiting_input" || b.thread_status == "waiting_input");
        if (a_wait != b_wait) return a_wait;
        if (a.pinned != b.pinned) return a.pinned;
        if (a.unread != b.unread) return a.unread;
        if (a.updated_at != b.updated_at) return a.updated_at > b.updated_at;
        return a.name < b.name;
    });
}

}  // namespace

RakazoClient::RakazoClient(std::string config_path)
    : config_path_(config_path.empty() ? default_config_path() : std::move(config_path)) {
    load_client_config(config_path_, config_);
    state_.active_space_id = config_.space_id;
    state_.device_bridge_name = config_.device_name.empty() ? UserDeviceBridge::default_device_name() : config_.device_name;
    state_.device_bridge_id = config_.device_id;
    if (!config_.server_url.empty() && !config_.bearer_token.empty()) {
        state_.phase = ConnectionPhase::Disconnected;
    } else {
        state_.phase = ConnectionPhase::Unconfigured;
    }

    device_bridge_ = std::make_unique<UserDeviceBridge>(
        default_computer_root(),
        4u * 1024u * 1024u,
        [this](const DeviceBridgeStatus &st) {
            std::lock_guard<std::mutex> lk(mutex_);
            state_.device_bridge_status = st.state;
            state_.device_bridge_connected = st.connected;
            state_.device_bridge_active_jobs = st.active_jobs;
            if (!st.device_name.empty()) state_.device_bridge_name = st.device_name;
            state_.device_bridge_id = st.device_id;
            state_.device_bridge_error = st.error;
            bump_revision_locked();
        },
        [this](const std::string &dev_id,
               const std::string &dev_tok,
               const std::string &uid,
               const std::string &srv,
               const std::string &dname) {
            std::lock_guard<std::mutex> lk(mutex_);
            config_.device_id = dev_id;
            config_.device_token = dev_tok;
            config_.device_user_id = uid;
            config_.device_server_url = srv;
            config_.device_name = dname;
            std::string serr;
            save_client_config(config_path_, config_, serr);
            state_.device_bridge_id = dev_id;
            state_.device_bridge_name = dname;
            bump_revision_locked();
        },
        [this]() {
            std::lock_guard<std::mutex> lk(mutex_);
            config_.device_id.clear();
            secure_wipe(config_.device_token);
            config_.device_user_id.clear();
            config_.device_server_url.clear();
            std::string serr;
            save_client_config(config_path_, config_, serr);
            state_.device_bridge_id.clear();
            bump_revision_locked();
        });
}

RakazoClient::~RakazoClient() {
    shutdown();
}

void RakazoClient::start() {
    {
        std::lock_guard<std::mutex> lk(mutex_);
        if (started_) return;
        HttpClient::global_init();
        stop_.store(false);
        started_ = true;
        worker_thread_ = std::thread(&RakazoClient::worker_loop, this);
        stt_thread_ = std::thread(&RakazoClient::stt_loop, this);
        tts_fetch_thread_ = std::thread(&RakazoClient::tts_fetch_loop, this);
        tts_play_thread_ = std::thread(&RakazoClient::tts_play_loop, this);
        image_thread_ = std::thread(&RakazoClient::image_loop, this);
        thread_sse_thread_ = std::thread(&RakazoClient::thread_sse_loop, this);
        notify_sse_thread_ = std::thread(&RakazoClient::notify_sse_loop, this);
    }
    if (device_bridge_) device_bridge_->start();
}

void RakazoClient::shutdown() {
    {
        std::lock_guard<std::mutex> lk(mutex_);
        if (!started_) return;
        stop_.store(true);
        thread_sse_wanted_ = false;
        notify_sse_wanted_ = false;
        stt_epoch_.fetch_add(1);
        stt_queue_.clear();
        stt_parts_.clear();
        stt_chunk_count_ = 0;
        voice_turn_active_ = false;
        stop_speaking_locked(true);
        bump_stream_epochs_locked();
        started_ = false;
    }
    if (device_bridge_) device_bridge_->shutdown();
    audio_recorder_.cancel();
    audio_player_.stop();
    cmd_cv_.notify_all();
    stt_cv_.notify_all();
    tts_fetch_cv_.notify_all();
    tts_play_cv_.notify_all();
    image_cv_.notify_all();
    sse_cv_.notify_all();
    if (worker_thread_.joinable()) worker_thread_.join();
    if (stt_thread_.joinable()) stt_thread_.join();
    if (tts_fetch_thread_.joinable()) tts_fetch_thread_.join();
    if (tts_play_thread_.joinable()) tts_play_thread_.join();
    if (image_thread_.joinable()) image_thread_.join();
    if (thread_sse_thread_.joinable()) thread_sse_thread_.join();
    if (notify_sse_thread_.joinable()) notify_sse_thread_.join();
    HttpClient::global_cleanup();
}

ClientConfig RakazoClient::config() const {
    std::lock_guard<std::mutex> lk(mutex_);
    return config_;
}

ClientSnapshot RakazoClient::snapshot() const {
    std::lock_guard<std::mutex> lk(mutex_);
    return state_;
}

void RakazoClient::bump_revision_locked() {
    state_.revision++;
}

void RakazoClient::bump_stream_epochs_locked() {
    thread_sse_epoch_.fetch_add(1);
    notify_sse_epoch_.fetch_add(1);
}

void RakazoClient::enqueue(Command cmd) {
    {
        std::lock_guard<std::mutex> lk(mutex_);
        queue_.push_back(std::move(cmd));
        state_.busy = true;
        bump_revision_locked();
    }
    cmd_cv_.notify_one();
}

void RakazoClient::test_server(const std::string &server_url) {
    Command c{CmdKind::TestServer};
    c.a = server_url;
    enqueue(std::move(c));
}

void RakazoClient::sign_in_password(const std::string &server_url,
                                    const std::string &email,
                                    const std::string &password) {
    Command c{CmdKind::SignInPassword};
    c.a = server_url;
    c.b = email;
    c.c = password;
    enqueue(std::move(c));
}

void RakazoClient::request_email_otp(const std::string &server_url, const std::string &email) {
    Command c{CmdKind::RequestOtp};
    c.a = server_url;
    c.b = email;
    enqueue(std::move(c));
}

void RakazoClient::sign_in_email_otp(const std::string &server_url,
                                     const std::string &email,
                                     const std::string &otp) {
    Command c{CmdKind::SignInOtp};
    c.a = server_url;
    c.b = email;
    c.c = otp;
    enqueue(std::move(c));
}

void RakazoClient::connect_saved() {
    enqueue(Command{CmdKind::ConnectSaved});
}

void RakazoClient::sign_out() {
    enqueue(Command{CmdKind::SignOut});
}

void RakazoClient::refresh_roster() {
    enqueue(Command{CmdKind::RefreshRoster});
}

void RakazoClient::select_space(const std::string &space_id) {
    Command c{CmdKind::SelectSpace};
    c.a = space_id;
    enqueue(std::move(c));
}

void RakazoClient::open_chat(const std::string &space_id, const std::string &chat_id, bool is_group) {
    {
        std::lock_guard<std::mutex> lk(mutex_);
        // Immediately reflect switched agent in UI & drop stale queued OpenChat / image fetches
        if (state_.thread.chat_id != chat_id || state_.thread.space_id != space_id ||
            state_.thread.is_group != is_group) {
            state_.thread = ThreadView{};
            state_.thread.space_id = space_id;
            state_.thread.chat_id = chat_id;
            state_.thread.is_group = is_group;
            state_.thread.loaded = false;
            for (const auto &ch : state_.chats) {
                if (ch.id == chat_id && ch.space_id == space_id) {
                    state_.thread.chat_name = ch.name;
                    state_.thread.chat_color = ch.color;
                    break;
                }
            }
            // Stop previous chat's TTS and reset streaming speaker when switching agents
            stop_speaking_locked(false);
            reply_speaker_.reset();
            voice_turn_active_ = false;
            // Cancel pending image downloads from previous chat so new chat's images load immediately
            image_queue_.clear();
            // Clear transient error entries so re-entering a chat retries failed images
            for (auto it = image_cache_.begin(); it != image_cache_.end();) {
                if (it->second.status == "error" || it->second.status == "loading") {
                    image_lru_.remove(it->first);
                    it = image_cache_.erase(it);
                } else {
                    ++it;
                }
            }
            bump_revision_locked();
        }
        // Coalesce rapid Left/Right agent switches: drop any earlier queued OpenChat
        for (auto it = queue_.begin(); it != queue_.end();) {
            if (it->kind == CmdKind::OpenChat) it = queue_.erase(it);
            else ++it;
        }
    }
    Command c{CmdKind::OpenChat};
    c.a = space_id;
    c.b = chat_id;
    c.flag = is_group;
    enqueue(std::move(c));
}

void RakazoClient::close_chat() {
    {
        std::lock_guard<std::mutex> lk(mutex_);
        thread_sse_wanted_ = false;
        sse_chat_id_.clear();
        thread_sse_epoch_.fetch_add(1);
        state_.sse_thread_connected = false;
        bump_revision_locked();
    }
    sse_cv_.notify_all();
}

void RakazoClient::refresh_thread() {
    enqueue(Command{CmdKind::RefreshThread});
}

void RakazoClient::load_older_messages() {
    enqueue(Command{CmdKind::LoadOlder});
}

void RakazoClient::send_message(const std::string &text) {
    Command c{CmdKind::SendMessage};
    c.a = text;
    enqueue(std::move(c));
}

void RakazoClient::retry_pending_send() {
    enqueue(Command{CmdKind::RetrySend});
}

void RakazoClient::discard_pending_send() {
    std::lock_guard<std::mutex> lk(mutex_);
    state_.pending_send_failed = false;
    state_.pending_send_text.clear();
    pending_send_nonce_.clear();
    bump_revision_locked();
}

void RakazoClient::stop_run() {
    enqueue(Command{CmdKind::StopRun});
}

void RakazoClient::retry_run() {
    enqueue(Command{CmdKind::RetryRun});
}

void RakazoClient::answer_ask(const AskPrompt &ask,
                              const std::string &action_id,
                              const std::string &text_override) {
    Command c{CmdKind::AnswerAsk};
    c.ask = ask;
    c.a = action_id;
    c.b = text_override;
    enqueue(std::move(c));
}

void RakazoClient::load_routines(const std::string &bot_id) {
    Command c{CmdKind::LoadRoutines};
    c.a = bot_id;
    enqueue(std::move(c));
}

void RakazoClient::toggle_routine(const std::string &routine_id, bool active) {
    Command c{CmdKind::ToggleRoutine};
    c.a = routine_id;
    c.flag = active;
    enqueue(std::move(c));
}

void RakazoClient::trigger_routine(const std::string &routine_id) {
    Command c{CmdKind::TriggerRoutine};
    c.a = routine_id;
    enqueue(std::move(c));
}

void RakazoClient::set_language(const std::string &lang) {
    std::lock_guard<std::mutex> lk(mutex_);
    config_.language = lang;
    std::string err;
    save_client_config(config_path_, config_, err);
    bump_revision_locked();
}

void RakazoClient::set_auto_mark_read(bool enabled) {
    std::lock_guard<std::mutex> lk(mutex_);
    config_.auto_mark_read = enabled;
    std::string err;
    save_client_config(config_path_, config_, err);
    bump_revision_locked();
}

void RakazoClient::set_auto_speak(bool enabled) {
    {
        std::lock_guard<std::mutex> lk(mutex_);
        config_.auto_speak = enabled;
        if (!enabled) {
            stop_speaking_locked(true);
        } else {
            for (auto it = state_.thread.messages.rbegin(); it != state_.thread.messages.rend(); ++it) {
                if (it->role == "bot" && !it->id.empty()) {
                    last_spoken_msg_id_ = it->id;
                    break;
                }
            }
            reply_speaker_.reset();
        }
        std::string err;
        save_client_config(config_path_, config_, err);
        bump_revision_locked();
    }
    tts_fetch_cv_.notify_all();
    tts_play_cv_.notify_all();
}

void RakazoClient::set_voice_vad_auto_stop(bool enabled) {
    std::lock_guard<std::mutex> lk(mutex_);
    config_.voice_vad_auto_stop = enabled;
    std::string err;
    save_client_config(config_path_, config_, err);
    bump_revision_locked();
}

void RakazoClient::set_voice_continuous(bool enabled) {
    std::lock_guard<std::mutex> lk(mutex_);
    config_.voice_continuous = enabled;
    if (!enabled) voice_turn_active_ = false;
    else config_.voice_vad_auto_stop = true;
    std::string err;
    save_client_config(config_path_, config_, err);
    bump_revision_locked();
}

void RakazoClient::set_mic_source(const std::string &mic_source) {
    std::lock_guard<std::mutex> lk(mutex_);
    config_.mic_source = (mic_source == "DMIC") ? "DMIC" : "AMIC";
    std::string err;
    save_client_config(config_path_, config_, err);
    bump_revision_locked();
}

void RakazoClient::set_stream_replies(bool enabled) {
    {
        std::lock_guard<std::mutex> lk(mutex_);
        config_.stream_replies = enabled;
        std::string err;
        save_client_config(config_path_, config_, err);
        bump_revision_locked();
    }
    Command c{CmdKind::SyncStreamPref};
    c.flag = enabled;
    enqueue(std::move(c));
}

void RakazoClient::set_show_tool_activity(bool enabled) {
    std::lock_guard<std::mutex> lk(mutex_);
    config_.show_tool_activity = enabled;
    std::string err;
    save_client_config(config_path_, config_, err);
    bump_revision_locked();
}

void RakazoClient::set_load_remote_images(bool enabled) {
    std::lock_guard<std::mutex> lk(mutex_);
    config_.load_remote_images = enabled;
    if (!enabled) {
        image_cache_.clear();
        image_lru_.clear();
        state_.image_revision++;
    }
    std::string err;
    save_client_config(config_path_, config_, err);
    bump_revision_locked();
}

void RakazoClient::set_auto_allow_computer(bool enabled) {
    {
        std::lock_guard<std::mutex> lk(mutex_);
        config_.auto_allow_computer = enabled;
        std::string err;
        save_client_config(config_path_, config_, err);
        bump_revision_locked();
    }
    Command c{CmdKind::SyncDeviceBridge};
    c.flag = false;
    enqueue(std::move(c));
}

void RakazoClient::reconnect_device_bridge() {
    Command c{CmdKind::SyncDeviceBridge};
    c.flag = true;
    enqueue(std::move(c));
}

void RakazoClient::set_sync_camera_skill(bool enabled) {
    {
        std::lock_guard<std::mutex> lk(mutex_);
        config_.sync_camera_skill = enabled;
        std::string err;
        save_client_config(config_path_, config_, err);
        if (!enabled) {
            state_.camera_skill_status = "disabled";
            state_.camera_skill_error.clear();
        }
        bump_revision_locked();
    }
    if (enabled) {
        Command c{CmdKind::SyncCameraSkill};
        c.flag = false;
        enqueue(std::move(c));
    }
}

void RakazoClient::sync_camera_skill_now(bool force) {
    Command c{CmdKind::SyncCameraSkill};
    c.flag = force;
    enqueue(std::move(c));
}

void RakazoClient::put_image_cache_locked(const std::string &key, ImageCacheEntry entry) {
    image_lru_.remove(key);
    image_lru_.push_back(key);
    image_cache_[key] = std::move(entry);
    constexpr size_t kMaxCached = 16;
    while (image_lru_.size() > kMaxCached) {
        std::string oldest = image_lru_.front();
        image_lru_.pop_front();
        image_cache_.erase(oldest);
    }
    state_.image_revision++;
    bump_revision_locked();
}

bool RakazoClient::get_cached_image(const std::string &key, ImageCacheEntry &out_entry) const {
    std::lock_guard<std::mutex> lk(mutex_);
    auto it = image_cache_.find(key);
    if (it == image_cache_.end()) return false;
    out_entry = it->second;
    return true;
}

std::string RakazoClient::request_artifact_image(const std::string &space_id,
                                                 const std::string &chat_id,
                                                 bool is_group,
                                                 const std::string &artifact_id,
                                                 bool force) {
    std::string key = "art:" + space_id + ":" + chat_id + ":" + artifact_id;
    if (artifact_id.empty() || chat_id.empty()) return key;
    ImageTask task;
    {
        std::lock_guard<std::mutex> lk(mutex_);
        if (!force && image_cache_.count(key) > 0) return key;
        if (config_.server_url.empty() || config_.bearer_token.empty()) return key;
        put_image_cache_locked(key, {"loading", "", ""});
        task.is_artifact = true;
        task.key = key;
        task.server = config_.server_url;
        task.token = config_.bearer_token;
        task.space_id = space_id;
        task.chat_id = chat_id;
        task.is_group = is_group;
        task.artifact_id = artifact_id;
        image_queue_.push_back(std::move(task));
    }
    image_cv_.notify_one();
    return key;
}

std::string RakazoClient::request_remote_image(const std::string &url, bool force) {
    std::string key = "url:" + url;
    // Support inline data:image/*;base64,... URLs directly without network I/O
    if (url.rfind("data:image/", 0) == 0) {
        size_t comma = url.find(";base64,");
        if (comma == std::string::npos) return key;
        std::string raw;
        if (base64_decode(url.substr(comma + 8), raw) && !raw.empty() && raw.size() <= 12u * 1024u * 1024u) {
            std::lock_guard<std::mutex> lk(mutex_);
            if (force || image_cache_.count(key) == 0) {
                put_image_cache_locked(key, {"ready", std::move(raw), ""});
            }
        }
        return key;
    }
    if (!is_safe_remote_image_url(url)) return key;
    {
        std::lock_guard<std::mutex> lk(mutex_);
        if (!force && image_cache_.count(key) > 0) return key;
        put_image_cache_locked(key, {"loading", "", ""});
        ImageTask task;
        task.is_artifact = false;
        task.key = key;
        task.url = url;
        image_queue_.push_back(std::move(task));
    }
    image_cv_.notify_one();
    return key;
}

void RakazoClient::sync_device_bridge_now(const std::string &server,
                                          const std::string &token,
                                          const std::string &user_id,
                                          bool force_reconnect) {
    if (!device_bridge_) return;
    bool enabled = false;
    std::string saved_id, saved_tok, saved_uid, saved_srv, dev_name;
    {
        std::lock_guard<std::mutex> lk(mutex_);
        enabled = config_.auto_allow_computer && !server.empty() && !token.empty();
        saved_id = config_.device_id;
        saved_tok = config_.device_token;
        saved_uid = config_.device_user_id;
        saved_srv = config_.device_server_url;
        dev_name = config_.device_name.empty() ? UserDeviceBridge::default_device_name() : config_.device_name;
    }
    if (!enabled) {
        if (!saved_tok.empty() && (!saved_srv.empty() || !server.empty())) {
            device_bridge_->revoke_and_disable(!saved_srv.empty() ? saved_srv : server, saved_tok);
        } else {
            device_bridge_->configure(false, server, "", "", "", "", dev_name, false);
        }
        return;
    }
    std::string use_id, use_tok;
    if (!saved_tok.empty() && saved_srv == server &&
        (user_id.empty() || saved_uid.empty() || saved_uid == user_id)) {
        use_id = saved_id;
        use_tok = saved_tok;
    }
    device_bridge_->configure(true, server, token, user_id, use_id, use_tok, dev_name, force_reconnect);
}

void RakazoClient::do_sync_camera_skill(const std::string &server,
                                        const std::string &token,
                                        const std::string &space_id,
                                        bool force) {
    // Always ensure the local standalone skill + script are provisioned on CardputerZero
    ensure_shared_kandao_skill();

    bool want_sync = false;
    {
        std::lock_guard<std::mutex> lk(mutex_);
        want_sync = config_.sync_camera_skill;
        if (!want_sync && !force) {
            state_.camera_skill_status = "disabled";
            state_.camera_skill_error.clear();
            bump_revision_locked();
            return;
        }
        if (server.empty() || token.empty()) {
            state_.camera_skill_status = "local";
            state_.camera_skill_error.clear();
            bump_revision_locked();
            return;
        }
        state_.camera_skill_status = "syncing";
        state_.camera_skill_error.clear();
        bump_revision_locked();
    }

    std::string body, err;
    long status = 0;
    if (!rpc_post(server, token, space_id, "/rpc/agentSkills/list",
                  wrap_orpc_input(nlohmann::json::object()).dump(), body, status, err)) {
        std::lock_guard<std::mutex> lk(mutex_);
        // Older servers without /rpc/agentSkills fall back cleanly to local PC Bridge skill
        state_.camera_skill_status = (status == 404) ? "local" : "error";
        state_.camera_skill_error = (status == 404) ? "" : err;
        bump_revision_locked();
        return;
    }

    nlohmann::json list_json;
    if (!unwrap_orpc_response(body, list_json, err) || !list_json.is_array()) {
        std::lock_guard<std::mutex> lk(mutex_);
        state_.camera_skill_status = "local";
        state_.camera_skill_error.clear();
        bump_revision_locked();
        return;
    }

    std::string existing_id;
    bool existing_read_only = false;
    std::string existing_source;
    for (const auto &entry : list_json) {
        if (!entry.is_object()) continue;
        std::string nm = entry.value("name", "");
        std::string low = nm;
        for (char &ch : low) ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
        if (low == kKandaoSkillName || low == "kandao focus") {
            existing_id = entry.value("id", "");
            existing_read_only = entry.value("readOnly", false);
            existing_source = entry.value("source", "user");
            break;
        }
    }

    std::string skill_md = load_kandao_skill_markdown();
    std::string skill_script = load_kandao_skill_script();
    std::string target_id = existing_id;

    if (existing_id.empty()) {
        nlohmann::json create_in = {{"content", skill_md}};
        std::string cbody, cerr;
        long cstatus = 0;
        if (!rpc_post(server, token, space_id, "/rpc/agentSkills/create",
                      wrap_orpc_input(create_in).dump(), cbody, cstatus, cerr)) {
            std::lock_guard<std::mutex> lk(mutex_);
            state_.camera_skill_status = "error";
            state_.camera_skill_error = cerr;
            bump_revision_locked();
            return;
        }
        nlohmann::json created;
        if (unwrap_orpc_response(cbody, created, cerr) && created.is_object()) {
            target_id = created.value("id", "");
        }
    } else if (!existing_read_only && existing_source == "user") {
        // Inspect existing skill content so we upgrade managed versions cleanly
        nlohmann::json get_in = {{"skillId", existing_id}};
        std::string gbody, gerr;
        long gstatus = 0;
        bool need_update = force;
        if (rpc_post(server, token, space_id, "/rpc/agentSkills/get",
                     wrap_orpc_input(get_in).dump(), gbody, gstatus, gerr)) {
            nlohmann::json got;
            if (unwrap_orpc_response(gbody, got, gerr) && got.is_object()) {
                std::string cur_content = got.value("content", "");
                bool has_current = (cur_content.find(kKandaoSkillMarker) != std::string::npos);
                bool is_managed = (cur_content.find(kKandaoSkillMarkerPrefix) != std::string::npos);
                if (!has_current && (is_managed || force)) {
                    need_update = true;
                }
            }
        }
        if (need_update) {
            nlohmann::json upd_in = {{"skillId", existing_id}, {"content", skill_md}};
            std::string ubody, uerr;
            long ustatus = 0;
            if (!rpc_post(server, token, space_id, "/rpc/agentSkills/update",
                          wrap_orpc_input(upd_in).dump(), ubody, ustatus, uerr)) {
                std::lock_guard<std::mutex> lk(mutex_);
                state_.camera_skill_status = "error";
                state_.camera_skill_error = uerr;
                bump_revision_locked();
                return;
            }
        }
    }

    // Attach/upgrade the standalone zero-dependency controller script beside SKILL.md
    if (!target_id.empty() && !existing_read_only && !skill_script.empty() && skill_script.size() < 95000u) {
        nlohmann::json file_in = {
            {"skillId", target_id},
            {"file", {{"path", "scripts/kandao_focus_ctl.py"}, {"content", skill_script}}},
        };
        std::string fbody, ferr;
        long fstatus = 0;
        rpc_post(server, token, space_id, "/rpc/agentSkills/update",
                 wrap_orpc_input(file_in).dump(), fbody, fstatus, ferr);
    }

    std::lock_guard<std::mutex> lk(mutex_);
    state_.camera_skill_status = "synced";
    state_.camera_skill_version = kKandaoSkillVersion;
    state_.camera_skill_error.clear();
    bump_revision_locked();
}

void RakazoClient::clear_error() {
    std::lock_guard<std::mutex> lk(mutex_);
    state_.error_message.clear();
    state_.voice_error.clear();
    bump_revision_locked();
}

void RakazoClient::stop_speaking_locked(bool seal_reply) {
    voice_epoch_.fetch_add(1);
    tts_text_queue_.clear();
    for (auto &clip : tts_play_queue_) {
        if (clip) {
            std::lock_guard<std::mutex> clk(clip->mu);
            clip->aborted = true;
            clip->eof = true;
            clip->cv.notify_all();
        }
    }
    tts_play_queue_.clear();
    if (active_tts_clip_) {
        std::lock_guard<std::mutex> clk(active_tts_clip_->mu);
        active_tts_clip_->aborted = true;
        active_tts_clip_->eof = true;
        active_tts_clip_->cv.notify_all();
        active_tts_clip_.reset();
    }
    tts_pending_items_ = 0;
    if (seal_reply) {
        reply_speaker_.seal();
    }
    state_.voice_preparing = false;
    state_.voice_speaking = false;
    state_.voice_speaking_msg_id.clear();
    state_.voice_speaking_caption.clear();
    audio_player_.stop();
}

void RakazoClient::stop_speaking() {
    {
        std::lock_guard<std::mutex> lk(mutex_);
        voice_turn_active_ = false;
        stop_speaking_locked(true);
        bump_revision_locked();
    }
    tts_fetch_cv_.notify_all();
    tts_play_cv_.notify_all();
}

void RakazoClient::trace_voice(const std::string &event, const std::string &kv) const {
    std::string path = resolve_voice_trace_path();
    if (path.empty()) return;

    auto now = std::chrono::system_clock::now();
    auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(now.time_since_epoch()) % 1000;
    std::time_t tt = std::chrono::system_clock::to_time_t(now);
    std::tm tm_val{};
#ifdef _WIN32
    localtime_s(&tm_val, &tt);
#else
    localtime_r(&tt, &tm_val);
#endif
    char tbuf[40];
    std::snprintf(tbuf, sizeof(tbuf), "%04d-%02d-%02d %02d:%02d:%02d.%03d",
                  tm_val.tm_year + 1900, tm_val.tm_mon + 1, tm_val.tm_mday,
                  tm_val.tm_hour, tm_val.tm_min, tm_val.tm_sec,
                  static_cast<int>(ms.count()));

    std::lock_guard<std::mutex> lk(trace_mu_);
    ensure_parent_dirs(path);
    struct stat st{};
    if (::stat(path.c_str(), &st) == 0 && st.st_size > 256 * 1024) {
        std::string bak = path + ".1";
        std::remove(bak.c_str());
        std::rename(path.c_str(), bak.c_str());
    }
    std::ofstream ofs(path, std::ios::app);
    if (!ofs.is_open()) return;
    ofs << tbuf << ' ' << event;
    if (!kv.empty()) ofs << ' ' << kv;
    ofs << '\n';
}

void RakazoClient::push_tts_utterances_locked(const std::vector<std::string> &utterances,
                                              const std::string &bot_id,
                                              const std::string &message_id,
                                              bool reset_existing,
                                              bool mark_final,
                                              const std::string &source,
                                              const std::string &run_key) {
    if (utterances.empty() || config_.server_url.empty() || config_.bearer_token.empty()) return;
    if (reset_existing) {
        stop_speaking_locked(false);
    }
    std::string eff_run = !run_key.empty() ? run_key : (!message_id.empty() ? message_id : "manual");
    if (eff_run != tts_turn_run_id_ || (reset_existing && source == "manual")) {
        tts_turn_run_id_ = eff_run;
        tts_turn_seq_ = 0;
        tts_turn_stream_count_ = 0;
        tts_turn_final_count_ = 0;
        tts_turn_chars_ = 0;
    }
    uint64_t ep = voice_epoch_.load();
    std::string sp = !state_.thread.space_id.empty() ? state_.thread.space_id : state_.active_space_id;
    int64_t now_ms = steady_now_ms();
    for (size_t i = 0; i < utterances.size(); ++i) {
        TtsTextTask t;
        t.epoch = ep;
        t.server = config_.server_url;
        t.token = config_.bearer_token;
        t.space_id = sp;
        t.lang = config_.language;
        t.text = utterances[i];
        t.bot_id = bot_id;
        t.message_id = message_id;
        t.source = source;
        t.run_key = eff_run;
        t.seq = ++tts_turn_seq_;
        t.enqueued_ms = now_ms;
        t.is_final = mark_final && (i + 1 == utterances.size());

        size_t chars = count_utf8_chars(t.text);
        tts_turn_chars_ += chars;
        if (source == "stream") tts_turn_stream_count_++;
        else if (source == "final") tts_turn_final_count_++;

        std::ostringstream oss;
        oss << "epoch=" << ep
            << " run=\"" << trace_preview(eff_run, 32) << "\""
            << " src=\"" << source << "\""
            << " seq=" << t.seq
            << " batch=" << utterances.size()
            << " chars=" << chars
            << " turn_chars=" << tts_turn_chars_
            << " preview=\"" << trace_preview(t.text, 28) << "\"";
        trace_voice("TTS_ENQUEUE", oss.str());

        tts_text_queue_.push_back(std::move(t));
        tts_pending_items_++;
    }
    if (!state_.voice_speaking) {
        state_.voice_preparing = true;
    }
    state_.voice_speaking_msg_id = message_id;
    state_.voice_error.clear();
    bump_revision_locked();
}

void RakazoClient::enqueue_speak_locked(const std::string &text,
                                        const std::string &bot_id,
                                        const std::string &message_id) {
    auto utts = split_utterances(text);
    if (utts.empty() && !text.empty()) utts.push_back(text);
    push_tts_utterances_locked(utts, bot_id, message_id, true, true);
}

void RakazoClient::speak_text(const std::string &text, const std::string &bot_id, const std::string &message_id) {
    {
        std::lock_guard<std::mutex> lk(mutex_);
        if (!state_.voice.ready && state_.voice.checked) {
            state_.voice_error = "Voice TTS not configured on server";
            bump_revision_locked();
            return;
        }
        enqueue_speak_locked(text, bot_id, message_id);
    }
    tts_fetch_cv_.notify_one();
}

void RakazoClient::speak_latest_bot_reply() {
    bool notify = false;
    {
        std::lock_guard<std::mutex> lk(mutex_);
        if (state_.voice_speaking || state_.voice_preparing) {
            voice_turn_active_ = false;
            stop_speaking_locked(true);
            bump_revision_locked();
            notify = true;
        } else {
            const ChatMessage *target = nullptr;
            for (auto it = state_.thread.messages.rbegin(); it != state_.thread.messages.rend(); ++it) {
                if (it->role == "bot") {
                    target = &(*it);
                    break;
                }
            }
            if (!target) {
                state_.voice_error = "No bot reply to speak";
                bump_revision_locked();
            } else {
                std::string spoken = extract_speakable_text(*target);
                if (spoken.empty()) {
                    state_.voice_error = "Nothing speakable in reply";
                    bump_revision_locked();
                } else {
                    std::string bot_id = state_.thread.is_group ? "" : state_.thread.chat_id;
                    last_spoken_msg_id_ = target->id;
                    enqueue_speak_locked(spoken, bot_id, target->id);
                    notify = true;
                }
            }
        }
    }
    if (notify) {
        tts_fetch_cv_.notify_all();
        tts_play_cv_.notify_all();
    }
}

void RakazoClient::start_voice_recording(int auto_endpoint_override) {
    std::string mic_source, server, token, space_id, lang;
    uint64_t epoch = 0;
    bool use_vad = false;
    {
        std::lock_guard<std::mutex> lk(mutex_);
        if (state_.voice_recording || state_.voice_transcribing) return;
        if (state_.voice.checked && !state_.voice.transcribe) {
            state_.voice_error = "Voice transcription not configured on server";
            bump_revision_locked();
            return;
        }
        stop_speaking_locked(true);
        epoch = stt_epoch_.fetch_add(1) + 1;
        stt_queue_.clear();
        stt_parts_.clear();
        stt_chunk_count_ = 0;
        mic_source = config_.mic_source;
        server = config_.server_url;
        token = config_.bearer_token;
        space_id = !state_.thread.space_id.empty() ? state_.thread.space_id : state_.active_space_id;
        lang = config_.language;
        use_vad = (auto_endpoint_override >= 0)
                      ? (auto_endpoint_override != 0)
                      : (config_.voice_continuous || config_.voice_vad_auto_stop);
        state_.voice_partial_text.clear();
        state_.voice_error.clear();
        bump_revision_locked();
    }
    tts_fetch_cv_.notify_all();
    tts_play_cv_.notify_all();

    auto on_phrase_chunk = [this, epoch, server, token, space_id, lang](std::vector<uint8_t> chunk_wav) {
        {
            std::lock_guard<std::mutex> lk(mutex_);
            if (stt_epoch_.load() != epoch || !state_.voice_recording) return;
            SttTask t;
            t.is_final = false;
            t.epoch = epoch;
            t.server = server;
            t.token = token;
            t.space_id = space_id;
            t.lang = lang;
            t.wav = std::move(chunk_wav);
            stt_queue_.push_back(std::move(t));
        }
        stt_cv_.notify_one();
    };

    auto on_vad_end = [this, epoch]() {
        bool should_finish = false;
        {
            std::lock_guard<std::mutex> lk(mutex_);
            if (stt_epoch_.load() == epoch && state_.voice_recording) {
                should_finish = true;
            }
        }
        if (should_finish) {
            finish_voice_recording(true);
        }
    };

    std::string err;
    if (!audio_recorder_.start(mic_source, err, std::move(on_phrase_chunk), std::move(on_vad_end), use_vad)) {
        std::lock_guard<std::mutex> lk(mutex_);
        state_.voice_recording = false;
        state_.voice_record_started_ms = 0;
        state_.voice_error = err.empty() ? "Mic capture failed" : err;
        bump_revision_locked();
        return;
    }

    std::lock_guard<std::mutex> lk(mutex_);
    state_.voice_recording = true;
    state_.voice_record_started_ms = audio_recorder_.started_ms();
    state_.voice_error.clear();
    bump_revision_locked();
}

void RakazoClient::finish_voice_recording(bool auto_send) {
    uint64_t epoch = 0;
    std::string server, token, space_id, lang;
    {
        std::lock_guard<std::mutex> lk(mutex_);
        if (!state_.voice_recording) return;
        epoch = stt_epoch_.load();
        server = config_.server_url;
        token = config_.bearer_token;
        space_id = !state_.thread.space_id.empty() ? state_.thread.space_id : state_.active_space_id;
        lang = config_.language;
        state_.voice_recording = false;
        state_.voice_record_started_ms = 0;
        state_.voice_transcribing = true;
        state_.voice_error.clear();
        bump_revision_locked();
    }

    std::thread([this, epoch, server, token, space_id, lang, auto_send]() {
        std::vector<uint8_t> wav;
        float rms = 0.0f;
        bool had_committed = false;
        std::string rerr;
        audio_recorder_.stop_tail_and_read(wav, rms, had_committed, rerr);
        {
            std::lock_guard<std::mutex> lk(mutex_);
            if (stop_.load() || stt_epoch_.load() != epoch) return;
            SttTask t;
            t.is_final = true;
            t.epoch = epoch;
            t.server = server;
            t.token = token;
            t.space_id = space_id;
            t.lang = lang;
            t.wav = std::move(wav);
            t.rms = rms;
            t.had_committed = had_committed;
            t.rec_error = std::move(rerr);
            t.auto_send = auto_send;
            stt_queue_.push_back(std::move(t));
        }
        stt_cv_.notify_one();
    }).detach();
}

void RakazoClient::cancel_voice_recording() {
    {
        std::lock_guard<std::mutex> lk(mutex_);
        stt_epoch_.fetch_add(1);
        stt_queue_.clear();
        stt_parts_.clear();
        stt_chunk_count_ = 0;
        voice_turn_active_ = false;
        state_.voice_recording = false;
        state_.voice_transcribing = false;
        state_.voice_record_started_ms = 0;
        state_.voice_partial_text.clear();
        state_.voice_error.clear();
        bump_revision_locked();
    }
    audio_recorder_.cancel();
    stt_cv_.notify_all();
}

void RakazoClient::transcribe_wav_bytes(const std::vector<uint8_t> &wav_bytes, bool auto_send) {
    {
        std::lock_guard<std::mutex> lk(mutex_);
        uint64_t ep = stt_epoch_.fetch_add(1) + 1;
        stt_queue_.clear();
        stt_parts_.clear();
        stt_chunk_count_ = 0;
        state_.voice_transcribing = true;
        state_.voice_partial_text.clear();
        state_.voice_error.clear();
        SttTask t;
        t.is_final = true;
        t.epoch = ep;
        t.server = config_.server_url;
        t.token = config_.bearer_token;
        t.space_id = !state_.thread.space_id.empty() ? state_.thread.space_id : state_.active_space_id;
        t.lang = config_.language;
        t.wav = wav_bytes;
        t.rms = 0.1f;
        t.had_committed = false;
        t.auto_send = auto_send;
        stt_queue_.push_back(std::move(t));
        bump_revision_locked();
    }
    stt_cv_.notify_one();
}

void RakazoClient::schedule_continuous_reopen() {
    std::string expected_chat;
    {
        std::lock_guard<std::mutex> lk(mutex_);
        if (!voice_turn_active_ || !config_.voice_continuous || stop_.load()) return;
        voice_turn_active_ = false;
        expected_chat = state_.thread.chat_id;
    }
    std::thread([this, expected_chat]() {
        // 650ms echo guard so mic does not pick up speaker room tail
        for (int i = 0; i < 13 && !stop_.load(); ++i) {
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
        }
        if (stop_.load()) return;
        {
            std::lock_guard<std::mutex> lk(mutex_);
            if (!config_.voice_continuous || state_.thread.chat_id != expected_chat ||
                state_.voice_recording || state_.voice_transcribing ||
                state_.voice_speaking || state_.voice_preparing || state_.thread.is_running()) {
                return;
            }
        }
        start_voice_recording(1);
    }).detach();
}

void RakazoClient::maybe_trigger_auto_speak_locked() {
    const ThreadView &tv = state_.thread;
    if (!tv.loaded || tv.chat_id.empty()) return;

    const ChatMessage *last_bot = nullptr;
    for (auto it = tv.messages.rbegin(); it != tv.messages.rend(); ++it) {
        if (it->role == "bot") {
            last_bot = &(*it);
            break;
        }
    }
    std::string last_bot_id = last_bot ? last_bot->id : "";

    if (last_spoken_chat_id_ != tv.chat_id) {
        last_spoken_chat_id_ = tv.chat_id;
        last_spoken_msg_id_ = last_bot_id;
        reply_speaker_.reset();
        return;
    }
    if (!config_.auto_speak || !state_.voice.ready || state_.voice_recording) {
        if (!tv.is_running()) {
            last_spoken_msg_id_ = last_bot_id;
            reply_speaker_.reset();
        }
        return;
    }

    std::string bot_id = tv.is_group ? "" : tv.chat_id;
    std::string run_key = !tv.run_id.empty() ? tv.run_id : tv.chat_id;

    // 1. STREAMING TTS: speak each completed sentence WHILE SSE thread.progress is still streaming!
    if (tv.is_running()) {
        if (!tv.live_progress_text.empty()) {
            auto fresh = reply_speaker_.take_streaming(run_key, tv.live_progress_text);
            if (!fresh.empty()) {
                push_tts_utterances_locked(fresh, bot_id, "live:" + run_key, false, false, "stream", run_key);
                tts_fetch_cv_.notify_one();
            }
        }
        return;
    }

    // 2. FINAL TAIL: speak ONLY the remaining unsaid sentences once the reply completes!
    if (!last_bot || last_bot->id.empty() || last_bot->id == last_spoken_msg_id_) return;
    last_spoken_msg_id_ = last_bot->id;
    std::string spoken = extract_speakable_text(*last_bot);
    if (spoken.empty()) {
        reply_speaker_.reset();
        return;
    }
    std::string final_run = !last_bot->run_id.empty() ? last_bot->run_id : run_key;
    auto remaining = reply_speaker_.take_final(final_run, spoken);
    if (!remaining.empty()) {
        bool has_live_queue = (tts_pending_items_ > 0 || state_.voice_speaking || state_.voice_preparing);
        push_tts_utterances_locked(remaining, bot_id, last_bot->id, !has_live_queue, true, "final", final_run);
        tts_fetch_cv_.notify_one();
    } else if (voice_turn_active_ && config_.voice_continuous && !state_.voice_speaking && !state_.voice_preparing) {
        std::thread([this]() { schedule_continuous_reopen(); }).detach();
    }
    if (tts_turn_run_id_ == final_run && tts_turn_seq_ > 0) {
        std::ostringstream oss;
        oss << "run=\"" << trace_preview(final_run, 32) << "\""
            << " total_sentences=" << tts_turn_seq_
            << " stream_sentences=" << tts_turn_stream_count_
            << " final_sentences=" << tts_turn_final_count_
            << " total_chars=" << tts_turn_chars_
            << " reply_chars=" << count_utf8_chars(spoken);
        trace_voice("TTS_TURN_SUMMARY", oss.str());
    }
}

std::vector<std::string> RakazoClient::build_headers(const std::string &token,
                                                     const std::string &space_id,
                                                     const std::string &lang) const {
    std::vector<std::string> hdrs;
    hdrs.push_back("Content-Type: application/json");
    hdrs.push_back("Origin: rakazo://");
    hdrs.push_back(accept_lang_header(lang));
    if (!token.empty()) {
        hdrs.push_back("Authorization: Bearer " + token);
    }
    if (!space_id.empty()) {
        hdrs.push_back("x-rakazo-space-id: " + space_id);
    }
    return hdrs;
}

bool RakazoClient::rpc_post(const std::string &server,
                            const std::string &token,
                            const std::string &space_id,
                            const std::string &path,
                            const std::string &input_json_str,
                            std::string &out_body,
                            long &out_status,
                            std::string &out_err,
                            size_t max_body_bytes,
                            long total_timeout_ms) {
    std::string lang;
    {
        std::lock_guard<std::mutex> lk(mutex_);
        lang = config_.language;
    }
    auto hdrs = build_headers(token, space_id, lang);
    HttpResponse res = HttpClient::request(
        "POST",
        server + path,
        hdrs,
        input_json_str,
        10000,
        total_timeout_ms,
        [this]() { return stop_.load(); },
        max_body_bytes);
    out_status = res.status_code;
    out_body = std::move(res.body);
    if (res.cancelled) {
        out_err = "Cancelled";
        return false;
    }
    if (!res.error.empty() || res.status_code < 200 || res.status_code >= 300) {
        out_err = extract_api_error(out_body, res.status_code, res.error);
        if (res.status_code == 401 && !token.empty()) {
            std::lock_guard<std::mutex> lk(mutex_);
            handle_auth_rejected_locked();
        }
        return false;
    }
    return true;
}

void RakazoClient::handle_auth_rejected_locked() {
    secure_wipe(config_.bearer_token);
    std::string err;
    save_client_config(config_path_, config_, err);
    state_.phase = ConnectionPhase::AuthRequired;
    state_.error_message = "Session expired, please sign in again";
    thread_sse_wanted_ = false;
    notify_sse_wanted_ = false;
    state_.sse_thread_connected = false;
    state_.sse_notify_connected = false;
    bump_stream_epochs_locked();
    if (device_bridge_) {
        device_bridge_->configure(false, "", "", "", "", "", config_.device_name, false);
    }
    bump_revision_locked();
    sse_cv_.notify_all();
}

void RakazoClient::do_bootstrap(const std::string &server, const std::string &token) {
    {
        std::lock_guard<std::mutex> lk(mutex_);
        state_.phase = ConnectionPhase::Connecting;
        state_.error_message.clear();
        state_.status_message = "Connecting...";
        bump_revision_locked();
    }

    std::string body, err;
    long status = 0;
    if (!rpc_post(server, token, "", "/rpc/me", wrap_orpc_input(nlohmann::json::object()).dump(),
                  body, status, err)) {
        std::lock_guard<std::mutex> lk(mutex_);
        if (state_.phase != ConnectionPhase::AuthRequired) {
            state_.phase = ConnectionPhase::Error;
            state_.error_message = err;
        }
        state_.status_message.clear();
        bump_revision_locked();
        return;
    }

    nlohmann::json me_json;
    UserProfile profile;
    if (!unwrap_orpc_response(body, me_json, err) || !parse_me_response(me_json, profile)) {
        std::lock_guard<std::mutex> lk(mutex_);
        state_.phase = ConnectionPhase::Error;
        state_.error_message = err.empty() ? "Invalid profile response" : err;
        bump_revision_locked();
        return;
    }

    std::string preferred_space;
    bool want_stream = true;
    {
        std::lock_guard<std::mutex> lk(mutex_);
        state_.me = profile;
        if (config_.email.empty() && !profile.email.empty()) config_.email = profile.email;
        preferred_space = !config_.space_id.empty() ? config_.space_id : profile.space_id;
        want_stream = config_.stream_replies;
    }

    if (want_stream && profile.stream_replies_pref == 0) {
        nlohmann::json pref_in = {{"chatPreferences", {{"streamReplies", true}}}};
        std::string pbody, perr;
        long pstatus = 0;
        rpc_post(server, token, preferred_space, "/rpc/preferences/update",
                 wrap_orpc_input(pref_in).dump(), pbody, pstatus, perr);
    }

    do_load_roster(server, token, preferred_space);

    bool ready_ok = false;
    {
        std::lock_guard<std::mutex> lk(mutex_);
        ready_ok = (state_.phase != ConnectionPhase::AuthRequired && state_.phase != ConnectionPhase::Error);
        if (ready_ok) {
            state_.phase = ConnectionPhase::Ready;
            state_.status_message = "Connected";
            notify_sse_wanted_ = true;
            notify_sse_epoch_.fetch_add(1);
        }
        bump_revision_locked();
    }
    sse_cv_.notify_all();
    if (ready_ok) {
        sync_device_bridge_now(server, token, profile.user_id, false);
        std::string active_sp;
        {
            std::lock_guard<std::mutex> lk(mutex_);
            active_sp = state_.active_space_id;
        }
        do_sync_camera_skill(server, token, active_sp, false);
    }
}

void RakazoClient::do_load_roster(const std::string &server,
                                  const std::string &token,
                                  const std::string &space_id) {
    std::string body, err;
    long status = 0;

    // 1. Optional organizations/list
    std::vector<Organization> orgs;
    std::string active_org;
    if (rpc_post(server, token, "", "/rpc/organizations/list",
                 wrap_orpc_input(nlohmann::json::object()).dump(), body, status, err)) {
        nlohmann::json org_data;
        if (unwrap_orpc_response(body, org_data, err)) {
            parse_organizations_response(org_data, orgs, active_org);
        }
    } else if (status == 401) {
        return;
    }

    // 2. spaces/list (scoped to desired space if set)
    body.clear();
    err.clear();
    if (!rpc_post(server, token, space_id, "/rpc/spaces/list",
                  wrap_orpc_input(nlohmann::json::object()).dump(), body, status, err)) {
        // Retry unscoped if saved space disappeared
        if (!space_id.empty() && status != 401) {
            body.clear();
            err.clear();
            if (!rpc_post(server, token, "", "/rpc/spaces/list",
                          wrap_orpc_input(nlohmann::json::object()).dump(), body, status, err)) {
                std::lock_guard<std::mutex> lk(mutex_);
                if (state_.phase != ConnectionPhase::AuthRequired) {
                    state_.phase = ConnectionPhase::Error;
                    state_.error_message = err;
                }
                bump_revision_locked();
                return;
            }
        } else {
            std::lock_guard<std::mutex> lk(mutex_);
            if (state_.phase != ConnectionPhase::AuthRequired) {
                state_.phase = ConnectionPhase::Error;
                state_.error_message = err;
            }
            bump_revision_locked();
            return;
        }
    }

    nlohmann::json sp_data;
    std::vector<SpaceInfo> spaces;
    std::vector<ChatItem> chats;
    std::string current_space;
    if (!unwrap_orpc_response(body, sp_data, err) ||
        !parse_spaces_response(sp_data, spaces, chats, current_space)) {
        std::lock_guard<std::mutex> lk(mutex_);
        state_.phase = ConnectionPhase::Error;
        state_.error_message = err.empty() ? "Invalid spaces response" : err;
        bump_revision_locked();
        return;
    }

    // Map org IDs onto spaces
    for (auto &sp : spaces) {
        for (const auto &org : orgs) {
            if (std::find(org.space_ids.begin(), org.space_ids.end(), sp.id) != org.space_ids.end()) {
                sp.organization_id = org.id;
                break;
            }
        }
    }

    // Pick selected space if requested one is still valid
    std::string chosen_space = current_space;
    if (!space_id.empty()) {
        for (const auto &sp : spaces) {
            if (sp.id == space_id) {
                chosen_space = space_id;
                break;
            }
        }
    }

    // 3. Optional pending approvals / waiting_input runs in chosen space
    std::vector<ActiveRunInfo> waiting_runs;
    nlohmann::json runs_in = {{"filter", "active"}, {"status", "waiting_input"}};
    body.clear();
    err.clear();
    if (rpc_post(server, token, chosen_space, "/rpc/runs/list",
                 wrap_orpc_input(runs_in).dump(), body, status, err)) {
        nlohmann::json runs_data;
        if (unwrap_orpc_response(body, runs_data, err)) {
            parse_runs_list(runs_data, waiting_runs);
        }
    }

    // 4. Optional voice status (TTS / STT readiness)
    VoiceStatus voice_status;
    body.clear();
    err.clear();
    if (rpc_post(server, token, chosen_space, "/rpc/voice/status",
                 wrap_orpc_input(nlohmann::json::object()).dump(), body, status, err)) {
        nlohmann::json vdata;
        if (unwrap_orpc_response(body, vdata, err)) {
            parse_voice_status(vdata, voice_status);
        }
    }

    sort_chats(chats);

    {
        std::lock_guard<std::mutex> lk(mutex_);
        state_.organizations = std::move(orgs);
        if (!active_org.empty()) state_.active_org_id = active_org;
        state_.spaces = std::move(spaces);
        state_.chats = std::move(chats);
        state_.waiting_runs = std::move(waiting_runs);
        if (voice_status.checked) state_.voice = voice_status;
        state_.active_space_id = chosen_space;
        if (config_.space_id != chosen_space && !chosen_space.empty()) {
            config_.space_id = chosen_space;
            std::string serr;
            save_client_config(config_path_, config_, serr);
        }
        state_.phase = ConnectionPhase::Ready;
        state_.error_message.clear();
        bump_revision_locked();
    }
}

void RakazoClient::do_load_thread(const std::string &server,
                                  const std::string &token,
                                  const std::string &space_id,
                                  const std::string &chat_id,
                                  bool is_group) {
    nlohmann::json input = nlohmann::json::object();
    input[is_group ? "groupId" : "botId"] = chat_id;

    std::string body, err;
    long status = 0;
    if (!rpc_post(server, token, space_id, "/rpc/threads/get",
                  wrap_orpc_input(input).dump(), body, status, err)) {
        std::lock_guard<std::mutex> lk(mutex_);
        if (state_.phase != ConnectionPhase::AuthRequired) {
            state_.error_message = err;
        }
        bump_revision_locked();
        return;
    }

    nlohmann::json data;
    ThreadView tv;
    if (!unwrap_orpc_response(body, data, err) ||
        !parse_thread_snapshot(data, space_id, chat_id, is_group, tv)) {
        std::lock_guard<std::mutex> lk(mutex_);
        state_.error_message = err.empty() ? "Invalid thread response" : err;
        bump_revision_locked();
        return;
    }

    bool should_mark_read = false;
    {
        std::lock_guard<std::mutex> lk(mutex_);
        // If the user already switched to a different agent while this fetch was in flight,
        // discard the stale snapshot instead of snapping back to the old chat.
        if (!state_.thread.chat_id.empty() &&
            (state_.thread.chat_id != chat_id || state_.thread.space_id != space_id ||
             state_.thread.is_group != is_group)) {
            return;
        }
        for (const auto &c : state_.chats) {
            if (c.id == chat_id && c.space_id == space_id) {
                tv.chat_name = c.name;
                tv.chat_color = c.color;
                should_mark_read = config_.auto_mark_read && c.unread;
                break;
            }
        }
        // Keep live streaming buffer if same chat & still running
        if (state_.thread.chat_id == chat_id && state_.thread.space_id == space_id && tv.is_running()) {
            if (tv.live_progress_text.empty()) tv.live_progress_text = state_.thread.live_progress_text;
            if (tv.live_activity_text.empty()) tv.live_activity_text = state_.thread.live_activity_text;
        }
        tv.content_revision = state_.thread.content_revision + 1;
        state_.thread = std::move(tv);
        state_.error_message.clear();
        maybe_trigger_auto_speak_locked();

        bool target_changed = !thread_sse_wanted_ || sse_space_id_ != space_id ||
                              sse_chat_id_ != chat_id || sse_chat_is_group_ != is_group;
        sse_space_id_ = space_id;
        sse_chat_id_ = chat_id;
        sse_chat_is_group_ = is_group;
        sse_cursor_ = state_.thread.cursor;
        thread_sse_wanted_ = true;
        if (target_changed) {
            thread_sse_epoch_.fetch_add(1);
        }
        bump_revision_locked();
    }
    sse_cv_.notify_all();

    if (should_mark_read) {
        do_mark_read(server, token, space_id, chat_id, is_group);
    }
}

void RakazoClient::do_mark_read(const std::string &server,
                                const std::string &token,
                                const std::string &space_id,
                                const std::string &chat_id,
                                bool is_group) {
    nlohmann::json input = nlohmann::json::object();
    input[is_group ? "groupId" : "botId"] = chat_id;
    std::string body, err;
    long status = 0;
    if (rpc_post(server, token, space_id, "/rpc/threads/markRead",
                 wrap_orpc_input(input).dump(), body, status, err)) {
        std::lock_guard<std::mutex> lk(mutex_);
        for (auto &c : state_.chats) {
            if (c.id == chat_id && c.space_id == space_id && c.unread) {
                c.unread = false;
                for (auto &sp : state_.spaces) {
                    if (sp.id == space_id && sp.unread_count > 0) sp.unread_count--;
                }
                bump_revision_locked();
                break;
            }
        }
    }
}

void RakazoClient::worker_loop() {
    while (!stop_.load()) {
        Command cmd;
        {
            std::unique_lock<std::mutex> lk(mutex_);
            cmd_cv_.wait(lk, [this]() { return stop_.load() || !queue_.empty(); });
            if (stop_.load()) break;
            cmd = std::move(queue_.front());
            queue_.pop_front();
            state_.busy = true;
            bump_revision_locked();
        }

        std::string server, token, active_space, lang;
        {
            std::lock_guard<std::mutex> lk(mutex_);
            server = config_.server_url;
            token = config_.bearer_token;
            active_space = !state_.active_space_id.empty() ? state_.active_space_id : config_.space_id;
            lang = config_.language;
        }

        switch (cmd.kind) {
        case CmdKind::TestServer: {
            std::string norm, norm_err;
            if (!normalize_server_url(cmd.a, norm, norm_err)) {
                std::lock_guard<std::mutex> lk(mutex_);
                state_.capabilities = ServerCapabilities{};
                state_.error_message = norm_err;
                state_.status_message.clear();
                break;
            }
            auto hdrs = build_headers("", "", lang);
            HttpResponse hres = HttpClient::request(
                "POST", norm + "/rpc/health", hdrs,
                wrap_orpc_input(nlohmann::json::object()).dump(),
                8000, 12000, [this]() { return stop_.load(); });
            std::string version, perr;
            bool healthy = (hres.error.empty() && hres.status_code >= 200 && hres.status_code < 300 &&
                            parse_health_response(hres.body, version, perr));
            if (!healthy) {
                std::lock_guard<std::mutex> lk(mutex_);
                state_.capabilities = ServerCapabilities{};
                state_.capabilities.checked = true;
                state_.error_message = extract_api_error(hres.body, hres.status_code,
                                                         hres.error.empty() ? perr : hres.error);
                state_.status_message.clear();
                break;
            }
            ServerCapabilities caps;
            caps.checked = true;
            caps.healthy = true;
            caps.version = version;
            HttpResponse cres = HttpClient::request(
                "GET", norm + "/api/auth/capabilities", hdrs, "",
                8000, 12000, [this]() { return stop_.load(); });
            if (cres.error.empty() && cres.status_code >= 200 && cres.status_code < 300) {
                parse_auth_capabilities(cres.body, caps);
            }
            {
                std::lock_guard<std::mutex> lk(mutex_);
                config_.server_url = norm;
                std::string serr;
                save_client_config(config_path_, config_, serr);
                state_.capabilities = caps;
                state_.error_message.clear();
                state_.status_message = "Rakazo " + version + " OK";
            }
            break;
        }

        case CmdKind::SignInPassword: {
            std::string norm, norm_err;
            if (!normalize_server_url(cmd.a, norm, norm_err)) {
                secure_wipe(cmd.c);
                std::lock_guard<std::mutex> lk(mutex_);
                state_.error_message = norm_err;
                break;
            }
            {
                std::lock_guard<std::mutex> lk(mutex_);
                state_.phase = ConnectionPhase::Connecting;
                state_.error_message.clear();
                state_.status_message = "Signing in...";
                bump_revision_locked();
            }
            nlohmann::json payload = {{"email", cmd.b}, {"password", cmd.c}};
            std::string payload_str = payload.dump();
            secure_wipe(cmd.c);
            auto hdrs = build_headers("", "", lang);
            HttpResponse res = HttpClient::request(
                "POST", norm + "/api/auth/sign-in/email", hdrs, payload_str,
                8000, 15000, [this]() { return stop_.load(); });
            secure_wipe(payload_str);

            if (!res.error.empty() || res.status_code < 200 || res.status_code >= 300) {
                std::lock_guard<std::mutex> lk(mutex_);
                state_.phase = ConnectionPhase::AuthRequired;
                state_.error_message = extract_api_error(res.body, res.status_code, res.error);
                state_.status_message.clear();
                break;
            }
            std::string signed_tok = extract_signed_token(res.headers, res.body);
            if (signed_tok.empty()) {
                std::lock_guard<std::mutex> lk(mutex_);
                state_.phase = ConnectionPhase::AuthRequired;
                state_.error_message = "Missing signed session token";
                state_.status_message.clear();
                break;
            }
            {
                std::lock_guard<std::mutex> lk(mutex_);
                config_.server_url = norm;
                config_.email = cmd.b;
                config_.bearer_token = signed_tok;
                state_.otp_sent = false;
                std::string serr;
                save_client_config(config_path_, config_, serr);
            }
            do_bootstrap(norm, signed_tok);
            break;
        }

        case CmdKind::RequestOtp: {
            std::string norm, norm_err;
            if (!normalize_server_url(cmd.a, norm, norm_err)) {
                std::lock_guard<std::mutex> lk(mutex_);
                state_.error_message = norm_err;
                break;
            }
            nlohmann::json payload = {{"email", cmd.b}, {"type", "sign-in"}};
            auto hdrs = build_headers("", "", lang);
            HttpResponse res = HttpClient::request(
                "POST", norm + "/api/auth/email-otp/send-verification-otp", hdrs, payload.dump(),
                8000, 15000, [this]() { return stop_.load(); });
            std::lock_guard<std::mutex> lk(mutex_);
            if (!res.error.empty() || res.status_code < 200 || res.status_code >= 300) {
                state_.otp_sent = false;
                state_.error_message = extract_api_error(res.body, res.status_code, res.error);
            } else {
                config_.server_url = norm;
                config_.email = cmd.b;
                state_.otp_sent = true;
                state_.error_message.clear();
                state_.status_message = "Code sent to " + cmd.b;
            }
            break;
        }

        case CmdKind::SignInOtp: {
            std::string norm, norm_err;
            if (!normalize_server_url(cmd.a, norm, norm_err)) {
                std::lock_guard<std::mutex> lk(mutex_);
                state_.error_message = norm_err;
                break;
            }
            nlohmann::json payload = {{"email", cmd.b}, {"otp", cmd.c}};
            auto hdrs = build_headers("", "", lang);
            HttpResponse res = HttpClient::request(
                "POST", norm + "/api/auth/sign-in/email-otp", hdrs, payload.dump(),
                8000, 15000, [this]() { return stop_.load(); });
            if (!res.error.empty() || res.status_code < 200 || res.status_code >= 300) {
                std::lock_guard<std::mutex> lk(mutex_);
                state_.phase = ConnectionPhase::AuthRequired;
                state_.error_message = extract_api_error(res.body, res.status_code, res.error);
                break;
            }
            std::string signed_tok = extract_signed_token(res.headers, res.body);
            if (signed_tok.empty()) {
                std::lock_guard<std::mutex> lk(mutex_);
                state_.phase = ConnectionPhase::AuthRequired;
                state_.error_message = "Missing signed session token";
                break;
            }
            {
                std::lock_guard<std::mutex> lk(mutex_);
                config_.server_url = norm;
                config_.email = cmd.b;
                config_.bearer_token = signed_tok;
                state_.otp_sent = false;
                std::string serr;
                save_client_config(config_path_, config_, serr);
            }
            do_bootstrap(norm, signed_tok);
            break;
        }

        case CmdKind::ConnectSaved: {
            if (server.empty() || token.empty()) {
                std::lock_guard<std::mutex> lk(mutex_);
                state_.phase = ConnectionPhase::Unconfigured;
                break;
            }
            do_bootstrap(server, token);
            break;
        }

        case CmdKind::SignOut: {
            audio_recorder_.cancel();
            std::string dev_tok, dev_srv;
            {
                std::lock_guard<std::mutex> lk(mutex_);
                dev_tok = config_.device_token;
                dev_srv = config_.device_server_url.empty() ? server : config_.device_server_url;
            }
            if (device_bridge_) {
                device_bridge_->revoke_and_disable(dev_srv, dev_tok);
            }
            if (!server.empty() && !token.empty()) {
                auto hdrs = build_headers(token, "", lang);
                HttpClient::request("POST", server + "/api/auth/sign-out", hdrs, "{}",
                                    5000, 8000, [this]() { return stop_.load(); });
            }
            {
                std::lock_guard<std::mutex> lk(mutex_);
                secure_wipe(config_.bearer_token);
                config_.chat_id.clear();
                std::string serr;
                save_client_config(config_path_, config_, serr);
                thread_sse_wanted_ = false;
                notify_sse_wanted_ = false;
                stop_speaking_locked(true);
                reply_speaker_.reset();
                voice_turn_active_ = false;
                stt_epoch_.fetch_add(1);
                stt_queue_.clear();
                stt_parts_.clear();
                image_cache_.clear();
                image_lru_.clear();
                last_spoken_chat_id_.clear();
                last_spoken_msg_id_.clear();
                bump_stream_epochs_locked();
                state_.phase = ConnectionPhase::AuthRequired;
                state_.sse_thread_connected = false;
                state_.sse_notify_connected = false;
                state_.voice = VoiceStatus{};
                state_.voice_recording = false;
                state_.voice_transcribing = false;
                state_.voice_partial_text.clear();
                state_.voice_speaking_caption.clear();
                state_.voice_error.clear();
                state_.chats.clear();
                state_.spaces.clear();
                state_.organizations.clear();
                state_.waiting_runs.clear();
                state_.thread = ThreadView{};
                state_.routines.clear();
                state_.error_message.clear();
                state_.status_message = "Signed out";
            }
            stt_cv_.notify_all();
            tts_fetch_cv_.notify_all();
            tts_play_cv_.notify_all();
            sse_cv_.notify_all();
            break;
        }

        case CmdKind::RefreshRoster: {
            if (!server.empty() && !token.empty()) {
                do_load_roster(server, token, active_space);
            }
            break;
        }

        case CmdKind::SelectSpace: {
            if (!server.empty() && !token.empty()) {
                do_load_roster(server, token, cmd.a);
                {
                    std::lock_guard<std::mutex> lk(mutex_);
                    notify_sse_epoch_.fetch_add(1);
                }
                sse_cv_.notify_all();
            }
            break;
        }

        case CmdKind::OpenChat: {
            if (!server.empty() && !token.empty()) {
                {
                    std::lock_guard<std::mutex> lk(mutex_);
                    config_.space_id = cmd.a;
                    config_.chat_id = cmd.b;
                    config_.chat_is_group = cmd.flag;
                    std::string serr;
                    save_client_config(config_path_, config_, serr);
                    state_.thread.loaded = false;
                    state_.thread.chat_id = cmd.b;
                    state_.thread.space_id = cmd.a;
                    state_.thread.is_group = cmd.flag;
                    for (const auto &ch : state_.chats) {
                        if (ch.id == cmd.b && ch.space_id == cmd.a) {
                            state_.thread.chat_name = ch.name;
                            state_.thread.chat_color = ch.color;
                            break;
                        }
                    }
                    bump_revision_locked();
                }
                do_load_thread(server, token, cmd.a, cmd.b, cmd.flag);
            }
            break;
        }

        case CmdKind::RefreshThread: {
            std::string sp, cid;
            bool grp = false;
            {
                std::lock_guard<std::mutex> lk(mutex_);
                sp = state_.thread.space_id;
                cid = state_.thread.chat_id;
                grp = state_.thread.is_group;
                // Allow manual refresh to retry any failed image downloads
                for (auto it = image_cache_.begin(); it != image_cache_.end();) {
                    if (it->second.status == "error") {
                        image_lru_.remove(it->first);
                        it = image_cache_.erase(it);
                    } else {
                        ++it;
                    }
                }
            }
            if (!server.empty() && !token.empty() && !cid.empty()) {
                do_load_thread(server, token, sp, cid, grp);
            }
            break;
        }

        case CmdKind::LoadOlder: {
            std::string sp, cid;
            bool grp = false;
            int64_t before = -1;
            {
                std::lock_guard<std::mutex> lk(mutex_);
                sp = state_.thread.space_id;
                cid = state_.thread.chat_id;
                grp = state_.thread.is_group;
                before = state_.thread.older_cursor;
                if (before >= 0) {
                    state_.thread.loading_older = true;
                    bump_revision_locked();
                }
            }
            if (server.empty() || token.empty() || cid.empty() || before < 0) break;
            nlohmann::json input = nlohmann::json::object();
            input[grp ? "groupId" : "botId"] = cid;
            input["before"] = before;
            std::string body, err;
            long status = 0;
            if (!rpc_post(server, token, sp, "/rpc/threads/messages",
                          wrap_orpc_input(input).dump(), body, status, err)) {
                std::lock_guard<std::mutex> lk(mutex_);
                state_.thread.loading_older = false;
                state_.error_message = err;
                break;
            }
            nlohmann::json data;
            std::vector<ChatMessage> older;
            int64_t next_older = -1;
            if (unwrap_orpc_response(body, data, err) && parse_older_messages(data, older, next_older)) {
                std::lock_guard<std::mutex> lk(mutex_);
                if (state_.thread.chat_id == cid && state_.thread.space_id == sp) {
                    std::vector<ChatMessage> merged;
                    merged.reserve(older.size() + state_.thread.messages.size());
                    for (auto &m : older) merged.push_back(std::move(m));
                    for (auto &m : state_.thread.messages) {
                        bool dup = false;
                        for (const auto &o : merged) {
                            if (o.id == m.id) { dup = true; break; }
                        }
                        if (!dup) merged.push_back(std::move(m));
                    }
                    state_.thread.messages = std::move(merged);
                    state_.thread.older_cursor = next_older;
                    state_.thread.loading_older = false;
                    state_.thread.content_revision++;
                }
            } else {
                std::lock_guard<std::mutex> lk(mutex_);
                state_.thread.loading_older = false;
                state_.error_message = err;
            }
            break;
        }

        case CmdKind::SendMessage:
        case CmdKind::RetrySend: {
            std::string sp, cid, text, nonce;
            bool grp = false;
            bool is_running = false;
            {
                std::lock_guard<std::mutex> lk(mutex_);
                sp = state_.thread.space_id;
                cid = state_.thread.chat_id;
                grp = state_.thread.is_group;
                is_running = state_.thread.is_running();
                if (cmd.kind == CmdKind::SendMessage) {
                    text = cmd.a;
                    nonce = generate_client_nonce();
                    state_.pending_send_text = text;
                    pending_send_nonce_ = nonce;
                    state_.pending_send_failed = false;
                } else {
                    text = state_.pending_send_text;
                    nonce = pending_send_nonce_.empty() ? generate_client_nonce() : pending_send_nonce_;
                    state_.pending_send_failed = false;
                }
            }
            if (server.empty() || token.empty() || cid.empty() || text.empty()) break;

            nlohmann::json input = nlohmann::json::object();
            input[grp ? "groupId" : "botId"] = cid;
            input["text"] = text;
            input["clientNonce"] = nonce;

            const char *rpc_path = is_running ? "/rpc/threads/followUp" : "/rpc/threads/send";
            std::string body, err;
            long status = 0;
            if (!rpc_post(server, token, sp, rpc_path,
                          wrap_orpc_input(input).dump(), body, status, err)) {
                std::lock_guard<std::mutex> lk(mutex_);
                state_.pending_send_failed = true;
                if (state_.phase != ConnectionPhase::AuthRequired) {
                    state_.error_message = err;
                }
                break;
            }
            {
                std::lock_guard<std::mutex> lk(mutex_);
                state_.pending_send_failed = false;
                state_.pending_send_text.clear();
                pending_send_nonce_.clear();
                state_.thread.run_status = "running";
                state_.thread.live_activity_text = "Thinking...";
                state_.error_message.clear();
                bump_revision_locked();
            }
            do_load_thread(server, token, sp, cid, grp);
            break;
        }

        case CmdKind::StopRun: {
            std::string sp, cid;
            bool grp = false;
            {
                std::lock_guard<std::mutex> lk(mutex_);
                sp = state_.thread.space_id;
                cid = state_.thread.chat_id;
                grp = state_.thread.is_group;
            }
            if (server.empty() || token.empty() || cid.empty()) break;
            nlohmann::json input = nlohmann::json::object();
            input[grp ? "groupId" : "botId"] = cid;
            std::string body, err;
            long status = 0;
            if (!rpc_post(server, token, sp, "/rpc/threads/stop",
                          wrap_orpc_input(input).dump(), body, status, err)) {
                std::lock_guard<std::mutex> lk(mutex_);
                state_.error_message = err;
                break;
            }
            do_load_thread(server, token, sp, cid, grp);
            break;
        }

        case CmdKind::RetryRun: {
            std::string sp, cid, rid;
            bool grp = false;
            {
                std::lock_guard<std::mutex> lk(mutex_);
                sp = state_.thread.space_id;
                cid = state_.thread.chat_id;
                grp = state_.thread.is_group;
                rid = state_.thread.run_id;
            }
            if (server.empty() || token.empty() || cid.empty() || rid.empty()) break;
            nlohmann::json input = nlohmann::json::object();
            input[grp ? "groupId" : "botId"] = cid;
            input["runId"] = rid;
            std::string body, err;
            long status = 0;
            if (!rpc_post(server, token, sp, "/rpc/threads/retry",
                          wrap_orpc_input(input).dump(), body, status, err)) {
                std::lock_guard<std::mutex> lk(mutex_);
                state_.error_message = err;
                break;
            }
            do_load_thread(server, token, sp, cid, grp);
            break;
        }

        case CmdKind::AnswerAsk: {
            std::string sp, cid;
            bool grp = false;
            {
                std::lock_guard<std::mutex> lk(mutex_);
                sp = state_.thread.space_id;
                cid = state_.thread.chat_id;
                grp = state_.thread.is_group;
            }
            if (server.empty() || token.empty() || cid.empty()) break;

            nlohmann::json input = nlohmann::json::object();
            input[grp ? "groupId" : "botId"] = cid;
            input["messageId"] = cmd.ask.message_id;
            const char *path = "/rpc/threads/answer";
            if (cmd.ask.kind == "tool_question") {
                path = "/rpc/threads/answerToolQuestion";
                input["action"] = cmd.a;  // "accept" or "decline"
            } else {
                if (!cmd.ask.run_id.empty()) input["runId"] = cmd.ask.run_id;
                if (cmd.a == "__dismiss__") {
                    input["answer"] = "";
                    input["dismiss"] = true;
                } else {
                    input["answer"] = !cmd.b.empty() ? cmd.b : cmd.a;
                }
            }
            std::string body, err;
            long status = 0;
            if (!rpc_post(server, token, sp, path,
                          wrap_orpc_input(input).dump(), body, status, err)) {
                std::lock_guard<std::mutex> lk(mutex_);
                state_.error_message = err;
                break;
            }
            do_load_thread(server, token, sp, cid, grp);
            do_load_roster(server, token, sp);
            break;
        }

        case CmdKind::LoadRoutines: {
            if (server.empty() || token.empty() || cmd.a.empty()) break;
            nlohmann::json input = {{"botId", cmd.a}};
            std::string body, err;
            long status = 0;
            if (!rpc_post(server, token, active_space, "/rpc/routines/list",
                          wrap_orpc_input(input).dump(), body, status, err)) {
                std::lock_guard<std::mutex> lk(mutex_);
                state_.error_message = err;
                break;
            }
            nlohmann::json data;
            std::vector<RoutineInfo> routines;
            if (unwrap_orpc_response(body, data, err) && parse_routines_list(data, routines)) {
                std::lock_guard<std::mutex> lk(mutex_);
                state_.routines_bot_id = cmd.a;
                state_.routines = std::move(routines);
                state_.routines_loaded = true;
                state_.error_message.clear();
            } else {
                std::lock_guard<std::mutex> lk(mutex_);
                state_.error_message = err.empty() ? "Invalid routines response" : err;
            }
            break;
        }

        case CmdKind::ToggleRoutine: {
            if (server.empty() || token.empty() || cmd.a.empty()) break;
            nlohmann::json input = {{"routineId", cmd.a}, {"active", cmd.flag}};
            std::string body, err;
            long status = 0;
            if (!rpc_post(server, token, active_space, "/rpc/routines/update",
                          wrap_orpc_input(input).dump(), body, status, err)) {
                std::lock_guard<std::mutex> lk(mutex_);
                state_.error_message = err;
                break;
            }
            std::lock_guard<std::mutex> lk(mutex_);
            for (auto &r : state_.routines) {
                if (r.id == cmd.a) {
                    r.active = cmd.flag;
                    break;
                }
            }
            state_.error_message.clear();
            break;
        }

        case CmdKind::TriggerRoutine: {
            if (server.empty() || token.empty() || cmd.a.empty()) break;
            nlohmann::json input = {
                {"routineId", cmd.a},
                {"clientNonce", generate_client_nonce()},
            };
            std::string body, err;
            long status = 0;
            if (!rpc_post(server, token, active_space, "/rpc/routines/testRun",
                          wrap_orpc_input(input).dump(), body, status, err)) {
                std::lock_guard<std::mutex> lk(mutex_);
                state_.error_message = err;
                break;
            }
            std::lock_guard<std::mutex> lk(mutex_);
            state_.status_message = "Routine started";
            state_.error_message.clear();
            break;
        }

        case CmdKind::FinishVoiceRec:
        case CmdKind::TranscribeWav:
            break;

        case CmdKind::SyncStreamPref: {
            if (!server.empty() && !token.empty()) {
                nlohmann::json pref_in = {{"chatPreferences", {{"streamReplies", cmd.flag}}}};
                std::string body, err;
                long status = 0;
                rpc_post(server, token, active_space, "/rpc/preferences/update",
                         wrap_orpc_input(pref_in).dump(), body, status, err);
            }
            break;
        }

        case CmdKind::SyncDeviceBridge: {
            std::string uid;
            {
                std::lock_guard<std::mutex> lk(mutex_);
                uid = state_.me.user_id;
            }
            sync_device_bridge_now(server, token, uid, cmd.flag);
            break;
        }

        case CmdKind::SyncCameraSkill: {
            do_sync_camera_skill(server, token, active_space, cmd.flag);
            break;
        }
        }

        {
            std::lock_guard<std::mutex> lk(mutex_);
            state_.busy = !queue_.empty();
            bump_revision_locked();
        }
    }
}

void RakazoClient::thread_sse_loop() {
    int backoff_sec = 1;
    while (!stop_.load()) {
        uint64_t epoch = 0;
        std::string server, token, space_id, chat_id, lang;
        bool is_group = false;
        int64_t cursor = -1;
        {
            std::unique_lock<std::mutex> lk(mutex_);
            sse_cv_.wait_for(lk, std::chrono::milliseconds(500), [this]() {
                return stop_.load() || (thread_sse_wanted_ && !sse_chat_id_.empty());
            });
            if (stop_.load()) break;
            if (!thread_sse_wanted_ || sse_chat_id_.empty() ||
                config_.server_url.empty() || config_.bearer_token.empty()) {
                backoff_sec = 1;
                continue;
            }
            epoch = thread_sse_epoch_.load();
            server = config_.server_url;
            token = config_.bearer_token;
            lang = config_.language;
            space_id = sse_space_id_;
            chat_id = sse_chat_id_;
            is_group = sse_chat_is_group_;
            cursor = sse_cursor_;
        }

        nlohmann::json input = nlohmann::json::object();
        input[is_group ? "groupId" : "botId"] = chat_id;
        if (cursor >= 0) input["cursor"] = cursor;

        auto hdrs = build_headers(token, space_id, lang);
        SseParser parser;
        bool saw_data = false;

        auto should_stop = [this, epoch]() {
            return stop_.load() || thread_sse_epoch_.load() != epoch;
        };

        std::string err;
        long status = HttpClient::stream_sse(
            server + "/rpc/threads/subscribe",
            hdrs,
            wrap_orpc_input(input).dump(),
            [&](const char *chunk, size_t len) -> bool {
                if (should_stop()) return false;
                if (!saw_data) {
                    saw_data = true;
                    backoff_sec = 1;
                    std::lock_guard<std::mutex> lk(mutex_);
                    if (thread_sse_epoch_.load() == epoch) {
                        state_.sse_thread_connected = true;
                        bump_revision_locked();
                    }
                }
                return parser.feed(chunk, len, [&](const nlohmann::json &ev) {
                    bool resync = false;
                    {
                        std::lock_guard<std::mutex> lk(mutex_);
                        if (thread_sse_epoch_.load() != epoch) return;
                        if (state_.thread.chat_id == chat_id && state_.thread.space_id == space_id) {
                            if (apply_thread_sse_event(state_.thread, ev, resync)) {
                                sse_cursor_ = state_.thread.cursor;
                                maybe_trigger_auto_speak_locked();
                                bump_revision_locked();
                            }
                        }
                    }
                    if (resync && !should_stop()) {
                        refresh_thread();
                    }
                });
            },
            should_stop,
            err);

        {
            std::lock_guard<std::mutex> lk(mutex_);
            state_.sse_thread_connected = false;
            if (status == 401 && !should_stop()) {
                handle_auth_rejected_locked();
            } else {
                bump_revision_locked();
            }
        }

        if (should_stop()) {
            backoff_sec = 1;
            continue;
        }
        // Catch up snapshot after stream drop
        refresh_thread();

        std::unique_lock<std::mutex> lk(mutex_);
        sse_cv_.wait_for(lk, std::chrono::seconds(backoff_sec), should_stop);
        backoff_sec = std::min(backoff_sec * 2, 30);
    }
}

void RakazoClient::notify_sse_loop() {
    int backoff_sec = 1;
    while (!stop_.load()) {
        uint64_t epoch = 0;
        std::string server, token, space_id, lang;
        {
            std::unique_lock<std::mutex> lk(mutex_);
            sse_cv_.wait_for(lk, std::chrono::milliseconds(500), [this]() {
                return stop_.load() || notify_sse_wanted_;
            });
            if (stop_.load()) break;
            if (!notify_sse_wanted_ || config_.server_url.empty() || config_.bearer_token.empty()) {
                backoff_sec = 1;
                continue;
            }
            epoch = notify_sse_epoch_.load();
            server = config_.server_url;
            token = config_.bearer_token;
            space_id = state_.active_space_id;
            lang = config_.language;
        }

        auto hdrs = build_headers(token, space_id, lang);
        SseParser parser(16u * 1024u);
        bool saw_data = false;

        auto should_stop = [this, epoch]() {
            return stop_.load() || notify_sse_epoch_.load() != epoch;
        };

        std::string err;
        long status = HttpClient::stream_sse(
            server + "/rpc/notifications/subscribe",
            hdrs,
            wrap_orpc_input(nlohmann::json::object()).dump(),
            [&](const char *chunk, size_t len) -> bool {
                if (should_stop()) return false;
                if (!saw_data) {
                    saw_data = true;
                    backoff_sec = 1;
                    std::lock_guard<std::mutex> lk(mutex_);
                    if (notify_sse_epoch_.load() == epoch) {
                        state_.sse_notify_connected = true;
                        bump_revision_locked();
                    }
                }
                return parser.feed(chunk, len, [&](const nlohmann::json &ev) {
                    if (should_stop()) return;
                    std::string type = ev.value("type", "");
                    if (type == "roster" || type == "runs" || type == "organizations") {
                        refresh_roster();
                    } else if (type == "alert" && ev.contains("alert") && ev["alert"].is_object()) {
                        const auto &a = ev["alert"];
                        auto jstr = [&](const char *k, const char *def) -> std::string {
                            auto it = a.find(k);
                            return (it != a.end() && it->is_string()) ? it->get<std::string>() : def;
                        };
                        {
                            std::lock_guard<std::mutex> lk(mutex_);
                            state_.latest_alert.seq++;
                            state_.latest_alert.kind = jstr("kind", "info");
                            state_.latest_alert.title = jstr("title", "");
                            state_.latest_alert.body = jstr("body", "");
                            state_.latest_alert.space_id = jstr("spaceId", "");
                            state_.latest_alert.bot_id = jstr("botId", "");
                            state_.latest_alert.group_id = jstr("groupId", "");
                            state_.latest_alert.thread_id = jstr("threadId", "");
                            bump_revision_locked();
                        }
                        refresh_roster();
                    } else if (type == "routines") {
                        std::string rbot;
                        {
                            std::lock_guard<std::mutex> lk(mutex_);
                            rbot = state_.routines_bot_id;
                        }
                        if (!rbot.empty()) load_routines(rbot);
                    }
                });
            },
            should_stop,
            err);

        {
            std::lock_guard<std::mutex> lk(mutex_);
            state_.sse_notify_connected = false;
            if (status == 401 && !should_stop()) {
                handle_auth_rejected_locked();
            } else {
                bump_revision_locked();
            }
        }

        if (should_stop()) {
            backoff_sec = 1;
            continue;
        }
        std::unique_lock<std::mutex> lk(mutex_);
        sse_cv_.wait_for(lk, std::chrono::seconds(backoff_sec), should_stop);
        backoff_sec = std::min(backoff_sec * 2, 30);
    }
}

std::string RakazoClient::join_transcript_parts(const std::vector<std::string> &parts) {
    std::string out;
    for (const auto &raw : parts) {
        size_t s = 0;
        while (s < raw.size() && std::isspace(static_cast<unsigned char>(raw[s]))) ++s;
        size_t e = raw.size();
        while (e > s && std::isspace(static_cast<unsigned char>(raw[e - 1]))) --e;
        if (s >= e) continue;
        std::string t = raw.substr(s, e - s);
        if (out.empty()) {
            out = std::move(t);
        } else {
            bool non_ascii = (static_cast<unsigned char>(out.back()) >= 0x80u) ||
                             (static_cast<unsigned char>(t.front()) >= 0x80u);
            if (!non_ascii) out.push_back(' ');
            out += t;
        }
    }
    return out;
}

bool RakazoClient::transcribe_one_wav(const std::string &server,
                                      const std::string &token,
                                      const std::string &space_id,
                                      const std::string &lang,
                                      const std::vector<uint8_t> &wav,
                                      uint64_t stt_epoch,
                                      std::string &out_text,
                                      std::string &out_err) {
    out_text.clear();
    out_err.clear();
    if (server.empty() || token.empty() || wav.empty()) {
        out_err = "Not connected";
        return false;
    }
    if (stop_.load() || stt_epoch_.load() != stt_epoch) return false;

    nlohmann::json payload = {
        {"audioBase64", base64_encode(wav.data(), wav.size())},
        {"mimeType", "audio/wav"},
    };
    if (lang == "zh-CN" || lang == "auto") payload["language"] = "zh";
    else if (lang == "en") payload["language"] = "en";
    else if (lang == "ja") payload["language"] = "ja";

    auto hdrs = build_headers(token, space_id, lang);
    HttpResponse res = HttpClient::request(
        "POST",
        server + "/api/voice/transcribe",
        hdrs,
        payload.dump(),
        8000,
        30000,
        [this, stt_epoch]() { return stop_.load() || stt_epoch_.load() != stt_epoch; },
        512u * 1024u);

    if (stop_.load() || stt_epoch_.load() != stt_epoch) return false;
    if (!res.error.empty() || res.status_code < 200 || res.status_code >= 300) {
        if (res.status_code == 401) {
            std::lock_guard<std::mutex> lk(mutex_);
            handle_auth_rejected_locked();
            out_err = "Session expired";
        } else {
            out_err = extract_api_error(res.body, res.status_code, res.error);
        }
        return false;
    }
    try {
        auto j = nlohmann::json::parse(res.body);
        if (j.is_object() && j.contains("text") && j["text"].is_string()) {
            std::string t = j["text"].get<std::string>();
            while (!t.empty() && std::isspace(static_cast<unsigned char>(t.front()))) t.erase(t.begin());
            while (!t.empty() && std::isspace(static_cast<unsigned char>(t.back()))) t.pop_back();
            out_text = std::move(t);
            return true;
        }
    } catch (...) {
    }
    return true;
}

void RakazoClient::stt_loop() {
    while (!stop_.load()) {
        SttTask task;
        {
            std::unique_lock<std::mutex> lk(mutex_);
            stt_cv_.wait(lk, [this]() { return stop_.load() || !stt_queue_.empty(); });
            if (stop_.load()) break;
            task = std::move(stt_queue_.front());
            stt_queue_.pop_front();
        }
        if (stt_epoch_.load() != task.epoch) continue;

        if (!task.is_final) {
            if (task.wav.empty()) continue;
            int64_t t0 = steady_now_ms();
            std::string text, err;
            if (transcribe_one_wav(task.server, task.token, task.space_id, task.lang, task.wav, task.epoch, text, err) &&
                !text.empty()) {
                int64_t lat_ms = steady_now_ms() - t0;
                std::lock_guard<std::mutex> lk(mutex_);
                if (stt_epoch_.load() == task.epoch) {
                    int cidx = ++stt_chunk_count_;
                    std::ostringstream oss;
                    oss << "epoch=" << task.epoch
                        << " chunk=" << cidx
                        << " wav_bytes=" << task.wav.size()
                        << " chars=" << count_utf8_chars(text)
                        << " lat_ms=" << lat_ms
                        << " text=\"" << trace_preview(text, 28) << "\"";
                    trace_voice("STT_CHUNK", oss.str());
                    stt_parts_.push_back(std::move(text));
                    state_.voice_partial_text = join_transcript_parts(stt_parts_);
                    bump_revision_locked();
                }
            }
            continue;
        }

        // Final tail transcription & stitched turn submission
        std::string tail_err;
        int64_t tail_ms = 0;
        if (!task.wav.empty() && task.rms >= 0.000015f) {
            int64_t t0 = steady_now_ms();
            std::string tail_text;
            bool ok = transcribe_one_wav(task.server, task.token, task.space_id, task.lang, task.wav, task.epoch, tail_text, tail_err);
            tail_ms = steady_now_ms() - t0;
            if (ok && !tail_text.empty()) {
                std::lock_guard<std::mutex> lk(mutex_);
                if (stt_epoch_.load() == task.epoch) {
                    stt_parts_.push_back(std::move(tail_text));
                    state_.voice_partial_text = join_transcript_parts(stt_parts_);
                    bump_revision_locked();
                }
            }
        } else if (!task.had_committed) {
            if (!task.rec_error.empty()) tail_err = task.rec_error;
            else if (task.rms < 0.000015f) tail_err = "No speech detected";
        }

        bool can_send = false;
        std::string transcript;
        {
            std::lock_guard<std::mutex> lk(mutex_);
            if (stt_epoch_.load() != task.epoch) continue;
            transcript = join_transcript_parts(stt_parts_);
            int chunks = stt_chunk_count_;
            stt_parts_.clear();
            stt_chunk_count_ = 0;
            state_.voice_transcribing = false;
            state_.voice_partial_text.clear();
            if (transcript.empty()) {
                state_.voice_error = tail_err.empty() ? "Didn't catch that" : tail_err;
                std::ostringstream oss;
                oss << "epoch=" << task.epoch
                    << " wav_bytes=" << task.wav.size()
                    << " rms=" << task.rms
                    << " chunks=" << chunks
                    << " tail_ms=" << tail_ms
                    << " err=\"" << trace_preview(state_.voice_error, 32) << "\"";
                trace_voice("STT_EMPTY", oss.str());
                bump_revision_locked();
                continue;
            }
            state_.voice_error.clear();
            can_send = task.auto_send && !state_.thread.chat_id.empty();
            std::ostringstream oss;
            oss << "epoch=" << task.epoch
                << " wav_bytes=" << task.wav.size()
                << " rms=" << task.rms
                << " chunks=" << chunks
                << " total_chars=" << count_utf8_chars(transcript)
                << " tail_ms=" << tail_ms
                << " auto_send=" << (can_send ? 1 : 0)
                << " text=\"" << trace_preview(transcript, 28) << "\"";
            trace_voice("STT_FINAL", oss.str());
            if (can_send) {
                voice_turn_active_ = true;
            } else {
                state_.voice_transcript_text = transcript;
                state_.voice_transcript_seq++;
            }
            bump_revision_locked();
        }
        if (can_send) {
            send_message(transcript);
        }
    }
}

void RakazoClient::tts_fetch_loop() {
    while (!stop_.load()) {
        TtsTextTask task;
        {
            std::unique_lock<std::mutex> lk(mutex_);
            tts_fetch_cv_.wait(lk, [this]() { return stop_.load() || !tts_text_queue_.empty(); });
            if (stop_.load()) break;
            task = std::move(tts_text_queue_.front());
            tts_text_queue_.pop_front();
        }

        auto cancelled = [this, ep = task.epoch]() {
            return stop_.load() || voice_epoch_.load() != ep;
        };
        if (cancelled()) continue;

        auto clip = std::make_shared<TtsClipStream>();
        clip->epoch = task.epoch;
        clip->utterance = task.text;
        clip->message_id = task.message_id;
        clip->source = task.source;
        clip->run_key = task.run_key;
        clip->seq = task.seq;
        clip->enqueued_ms = task.enqueued_ms;
        clip->is_final = task.is_final;

        auto hdrs = build_headers(task.token, task.space_id, task.lang);
        nlohmann::json speak_in = {{"text", task.text}};
        if (!task.bot_id.empty()) speak_in["botId"] = task.bot_id;

        bool enqueued = false;
        std::string err_body, transport_err;
        int64_t fetch_start_ms = steady_now_ms();
        int64_t ttfb_ms = -1;
        size_t rx_bytes = 0;
        long status = HttpClient::stream_post(
            task.server + "/api/voice/speak",
            hdrs,
            speak_in.dump(),
            8000,
            45000,
            [&](long /*st*/, const std::vector<std::pair<std::string, std::string>> &resp_hdrs) -> bool {
                if (cancelled()) return false;
                ttfb_ms = steady_now_ms() - fetch_start_ms;
                for (const auto &kv : resp_hdrs) {
                    std::string k = kv.first;
                    for (char &ch : k) ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
                    if (k == "content-type") {
                        clip->mime_type = kv.second;
                        break;
                    }
                }
                {
                    std::lock_guard<std::mutex> lk(mutex_);
                    if (voice_epoch_.load() != task.epoch) return false;
                    tts_play_queue_.push_back(clip);
                    enqueued = true;
                }
                tts_play_cv_.notify_one();
                return true;
            },
            [&](const char *data, size_t len) -> bool {
                if (cancelled()) return false;
                if (len > 0) {
                    rx_bytes += len;
                    std::lock_guard<std::mutex> clk(clip->mu);
                    if (clip->aborted) return false;
                    clip->chunks.emplace_back(data, len);
                    clip->cv.notify_one();
                }
                return true;
            },
            cancelled,
            err_body,
            transport_err,
            6u * 1024u * 1024u);

        int64_t fetch_ms = steady_now_ms() - fetch_start_ms;
        {
            std::ostringstream oss;
            oss << "epoch=" << task.epoch
                << " run=\"" << trace_preview(task.run_key, 32) << "\""
                << " src=\"" << task.source << "\""
                << " seq=" << task.seq
                << " chars=" << count_utf8_chars(task.text)
                << " status=" << status
                << " mime=\"" << trace_preview(clip->mime_type, 24) << "\""
                << " bytes=" << rx_bytes
                << " ttfb_ms=" << (ttfb_ms >= 0 ? ttfb_ms : fetch_ms)
                << " fetch_ms=" << fetch_ms;
            if (!transport_err.empty()) oss << " err=\"" << trace_preview(transport_err, 32) << "\"";
            trace_voice("TTS_FETCH", oss.str());
        }

        {
            std::lock_guard<std::mutex> clk(clip->mu);
            if (!cancelled() && (!transport_err.empty() || status < 200 || status >= 300)) {
                clip->error = extract_api_error(err_body, status, transport_err);
            }
            clip->eof = true;
            clip->cv.notify_all();
        }

        if (!enqueued && !cancelled()) {
            std::lock_guard<std::mutex> lk(mutex_);
            if (voice_epoch_.load() == task.epoch) {
                if (tts_pending_items_ > 0) tts_pending_items_--;
                state_.voice_error = clip->error.empty() ? "Voice synthesis failed" : clip->error;
                if (tts_pending_items_ == 0 && !state_.voice_speaking) {
                    state_.voice_preparing = false;
                    state_.voice_speaking_msg_id.clear();
                    state_.voice_speaking_caption.clear();
                }
                bump_revision_locked();
            }
        }
    }
}

void RakazoClient::tts_play_loop() {
    while (!stop_.load()) {
        std::shared_ptr<TtsClipStream> clip;
        {
            std::unique_lock<std::mutex> lk(mutex_);
            tts_play_cv_.wait(lk, [this]() { return stop_.load() || !tts_play_queue_.empty(); });
            if (stop_.load()) break;
            clip = std::move(tts_play_queue_.front());
            tts_play_queue_.pop_front();
            active_tts_clip_ = clip;
        }
        if (!clip) continue;

        auto cancelled = [this, ep = clip->epoch]() {
            return stop_.load() || voice_epoch_.load() != ep;
        };

        const char *mute_env = std::getenv("M5_RAKAZO_DISABLE_AUDIO_PLAYBACK");
        bool playback_disabled = (mute_env && mute_env[0] && mute_env[0] != '0');

        if (!cancelled()) {
            std::lock_guard<std::mutex> lk(mutex_);
            if (voice_epoch_.load() == clip->epoch) {
                state_.voice_preparing = false;
                state_.voice_speaking = true;
                state_.voice_speaking_msg_id = clip->message_id;
                state_.voice_speaking_caption = clip->utterance;
                bump_revision_locked();
            }
        }

        std::string play_err;
        int64_t play_start_ms = steady_now_ms();
        int64_t first_chunk_ms = 0;
        bool saw_chunk = false;
        std::unique_ptr<AudioPlayer::StreamSession> session;
        if (!playback_disabled && !cancelled()) {
            session = audio_player_.open_stream(clip->mime_type, play_err);
        }

        while (!cancelled()) {
            std::string chunk;
            bool done = false;
            {
                std::unique_lock<std::mutex> clk(clip->mu);
                clip->cv.wait(clk, [&]() { return clip->aborted || !clip->chunks.empty() || clip->eof || cancelled(); });
                if (clip->aborted || cancelled()) break;
                if (!clip->chunks.empty()) {
                    chunk = std::move(clip->chunks.front());
                    clip->chunks.pop_front();
                } else if (clip->eof) {
                    done = true;
                }
            }
            if (!chunk.empty()) {
                if (!saw_chunk) {
                    saw_chunk = true;
                    first_chunk_ms = steady_now_ms();
                }
                if (session && !session->write(chunk.data(), chunk.size())) {
                    break;
                }
            }
            if (done) break;
        }

        if (session) {
            if (cancelled()) {
                session->abort();
            } else {
                session->finish(play_err);
            }
        }
        {
            int64_t play_done_ms = steady_now_ms();
            std::ostringstream oss;
            oss << "epoch=" << clip->epoch
                << " run=\"" << trace_preview(clip->run_key, 32) << "\""
                << " src=\"" << clip->source << "\""
                << " seq=" << clip->seq
                << " chars=" << count_utf8_chars(clip->utterance)
                << " first_chunk_ms=" << (saw_chunk ? (first_chunk_ms - play_start_ms) : 0)
                << " enqueue_to_sound_ms=" << ((saw_chunk && clip->enqueued_ms > 0) ? (first_chunk_ms - clip->enqueued_ms) : 0)
                << " play_ms=" << (play_done_ms - play_start_ms)
                << " aborted=" << (cancelled() ? 1 : 0);
            if (!play_err.empty()) oss << " err=\"" << trace_preview(play_err, 32) << "\"";
            trace_voice("TTS_PLAY", oss.str());
        }

        std::string fetch_err;
        {
            std::lock_guard<std::mutex> clk(clip->mu);
            fetch_err = clip->error;
        }

        bool reopen_mic = false;
        {
            std::lock_guard<std::mutex> lk(mutex_);
            if (active_tts_clip_ == clip) active_tts_clip_.reset();
            if (voice_epoch_.load() == clip->epoch) {
                if (tts_pending_items_ > 0) tts_pending_items_--;
                if (!fetch_err.empty()) state_.voice_error = fetch_err;
                else if (!play_err.empty() && !cancelled()) state_.voice_error = play_err;

                if (tts_pending_items_ == 0 && tts_text_queue_.empty() && tts_play_queue_.empty()) {
                    state_.voice_preparing = false;
                    state_.voice_speaking = false;
                    state_.voice_speaking_msg_id.clear();
                    state_.voice_speaking_caption.clear();
                    if (clip->is_final && voice_turn_active_ && config_.voice_continuous && !state_.thread.is_running()) {
                        reopen_mic = true;
                    }
                }
                bump_revision_locked();
            }
        }
        if (reopen_mic) {
            schedule_continuous_reopen();
        }
    }
}

void RakazoClient::image_loop() {
    constexpr size_t kMaxImageBytes = 12u * 1024u * 1024u;
    constexpr size_t kMaxArtifactRpcBytes = 18u * 1024u * 1024u;
    while (!stop_.load()) {
        ImageTask task;
        {
            std::unique_lock<std::mutex> lk(mutex_);
            image_cv_.wait(lk, [this]() { return stop_.load() || !image_queue_.empty(); });
            if (stop_.load()) break;
            // LIFO: newest / bottom-most images visible in the chat render first.
            task = std::move(image_queue_.back());
            image_queue_.pop_back();
        }
        if (stop_.load()) break;

        if (task.is_artifact) {
            nlohmann::json input = nlohmann::json::object();
            input[task.is_group ? "groupId" : "botId"] = task.chat_id;
            input["artifactId"] = task.artifact_id;
            std::string payload = wrap_orpc_input(input).dump();
            std::string body, err;
            long status = 0;
            bool ok = false;
            for (int attempt = 0; attempt < 2 && !stop_.load(); ++attempt) {
                body.clear();
                err.clear();
                status = 0;
                if (rpc_post(task.server, task.token, task.space_id, "/rpc/artifacts/get",
                             payload, body, status, err, kMaxArtifactRpcBytes, 45000)) {
                    ok = true;
                    break;
                }
                if (status >= 400 && status < 500) break;  // Do not retry 4xx
                std::this_thread::sleep_for(std::chrono::milliseconds(600));
            }
            if (!ok) {
                std::lock_guard<std::mutex> lk(mutex_);
                put_image_cache_locked(task.key, {"error", "", err.empty() ? "Fetch failed" : err});
                continue;
            }
            nlohmann::json data;
            std::string raw;
            if (!unwrap_orpc_response(body, data, err) || !data.is_object() ||
                !data.contains("contentBase64") || !data["contentBase64"].is_string() ||
                !base64_decode(data["contentBase64"].get<std::string>(), raw) ||
                raw.empty() || raw.size() > kMaxImageBytes) {
                std::lock_guard<std::mutex> lk(mutex_);
                put_image_cache_locked(task.key, {"error", "", "Invalid image artifact"});
                continue;
            }
            std::lock_guard<std::mutex> lk(mutex_);
            put_image_cache_locked(task.key, {"ready", std::move(raw), ""});
        } else {
            std::string raw;
            std::string fetch_err;
            for (int attempt = 0; attempt < 2 && !stop_.load(); ++attempt) {
                std::string cur_url = task.url;
                raw.clear();
                fetch_err.clear();
                bool retryable = false;
                for (int hop = 0; hop < 4; ++hop) {
                    if (!is_safe_remote_image_url(cur_url)) {
                        fetch_err = "Blocked URL";
                        break;
                    }
                    std::vector<std::string> hdrs = {"Accept: image/png,image/jpeg,image/webp,image/gif,image/*;q=0.5"};
                    HttpResponse res = HttpClient::request(
                        "GET", cur_url, hdrs, "", 10000, 30000,
                        [this]() { return stop_.load(); }, kMaxImageBytes);
                    if (!res.error.empty()) {
                        fetch_err = res.error;
                        retryable = !res.cancelled;
                        break;
                    }
                    if (res.status_code == 301 || res.status_code == 302 || res.status_code == 303 ||
                        res.status_code == 307 || res.status_code == 308) {
                        std::string loc;
                        for (const auto &kv : res.headers) {
                            std::string k = kv.first;
                            for (char &ch : k) ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
                            if (k == "location") { loc = kv.second; break; }
                        }
                        if (loc.empty()) {
                            fetch_err = "Redirect failed";
                            break;
                        }
                        if (loc.find("://") == std::string::npos && !loc.empty() && loc[0] == '/') {
                            size_t scheme_end = cur_url.find("://");
                            if (scheme_end != std::string::npos) {
                                size_t path_pos = cur_url.find('/', scheme_end + 3);
                                std::string origin = (path_pos == std::string::npos) ? cur_url : cur_url.substr(0, path_pos);
                                loc = origin + loc;
                            }
                        }
                        if (loc.find("://") == std::string::npos) {
                            fetch_err = "Redirect failed";
                            break;
                        }
                        cur_url = loc;
                        continue;
                    }
                    if (res.status_code < 200 || res.status_code >= 300 || res.body.empty()) {
                        fetch_err = "HTTP " + std::to_string(res.status_code);
                        retryable = (res.status_code >= 500);
                        break;
                    }
                    std::string ct;
                    for (const auto &kv : res.headers) {
                        std::string k = kv.first;
                        for (char &ch : k) ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
                        if (k == "content-type") { ct = kv.second; break; }
                    }
                    for (char &ch : ct) ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
                    if (ct.find("svg") != std::string::npos || ct.find("html") != std::string::npos) {
                        fetch_err = "Unsupported type";
                        break;
                    }
                    raw = std::move(res.body);
                    break;
                }
                if (!raw.empty() && fetch_err.empty()) break;
                if (!retryable) break;
                std::this_thread::sleep_for(std::chrono::milliseconds(600));
            }
            std::lock_guard<std::mutex> lk(mutex_);
            if (!fetch_err.empty() || raw.empty()) {
                put_image_cache_locked(task.key, {"error", "", fetch_err.empty() ? "Image failed" : fetch_err});
            } else {
                put_image_cache_locked(task.key, {"ready", std::move(raw), ""});
            }
        }
    }
}

}  // namespace rakazo
