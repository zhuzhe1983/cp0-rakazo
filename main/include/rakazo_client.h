#pragma once

#include "rakazo_audio.h"
#include "rakazo_device_bridge.h"
#include "rakazo_types.h"

#include <atomic>
#include <condition_variable>
#include <deque>
#include <list>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <thread>

namespace rakazo {

class RakazoClient {
public:
    explicit RakazoClient(std::string config_path = "");
    ~RakazoClient();

    void start();
    void shutdown();

    ClientConfig config() const;
    ClientSnapshot snapshot() const;

    // Async user intents (never block UI thread)
    void test_server(const std::string &server_url);
    void sign_in_password(const std::string &server_url,
                          const std::string &email,
                          const std::string &password);
    void request_email_otp(const std::string &server_url, const std::string &email);
    void sign_in_email_otp(const std::string &server_url,
                           const std::string &email,
                           const std::string &otp);
    void connect_saved();
    void sign_out();
    void refresh_roster();
    void select_space(const std::string &space_id);
    void open_chat(const std::string &space_id, const std::string &chat_id, bool is_group);
    void close_chat();
    void refresh_thread();
    void load_older_messages();
    void send_message(const std::string &text);
    void retry_pending_send();
    void discard_pending_send();
    void stop_run();
    void retry_run();
    void answer_ask(const AskPrompt &ask, const std::string &action_id, const std::string &text_override = "");
    void load_routines(const std::string &bot_id);
    void toggle_routine(const std::string &routine_id, bool active);
    void trigger_routine(const std::string &routine_id);

    // Voice input (STT) and spoken reply output (TTS)
    void start_voice_recording();
    void finish_voice_recording(bool auto_send);
    void cancel_voice_recording();
    void transcribe_wav_bytes(const std::vector<uint8_t> &wav_bytes, bool auto_send);
    void speak_text(const std::string &text, const std::string &bot_id = "", const std::string &message_id = "");
    void speak_latest_bot_reply();
    void stop_speaking();

    void set_language(const std::string &lang);
    void set_auto_mark_read(bool enabled);
    void set_auto_speak(bool enabled);
    void set_mic_source(const std::string &mic_source);
    void set_stream_replies(bool enabled);
    void set_show_tool_activity(bool enabled);
    void set_load_remote_images(bool enabled);
    void set_auto_allow_computer(bool enabled);
    void reconnect_device_bridge();
    void clear_error();

    // Bounded async image cache (Rakazo image artifacts & Markdown web images)
    std::string request_artifact_image(const std::string &space_id,
                                       const std::string &chat_id,
                                       bool is_group,
                                       const std::string &artifact_id,
                                       bool force = false);
    std::string request_remote_image(const std::string &url, bool force = false);
    bool get_cached_image(const std::string &key, ImageCacheEntry &out_entry) const;

private:
    enum class CmdKind {
        TestServer,
        SignInPassword,
        RequestOtp,
        SignInOtp,
        ConnectSaved,
        SignOut,
        RefreshRoster,
        SelectSpace,
        OpenChat,
        RefreshThread,
        LoadOlder,
        SendMessage,
        RetrySend,
        StopRun,
        RetryRun,
        AnswerAsk,
        LoadRoutines,
        ToggleRoutine,
        TriggerRoutine,
        FinishVoiceRec,
        TranscribeWav,
        SyncStreamPref,
        SyncDeviceBridge,
    };

    struct Command {
        CmdKind kind = CmdKind::RefreshRoster;
        std::string a;
        std::string b;
        std::string c;
        bool flag = false;
        AskPrompt ask;
        std::vector<uint8_t> bytes;
        Command() = default;
        explicit Command(CmdKind k) : kind(k) {}
    };

    struct SpeakTask {
        uint64_t epoch = 0;
        std::string server;
        std::string token;
        std::string space_id;
        std::string lang;
        std::string text;
        std::string bot_id;
        std::string message_id;
    };

    struct ImageTask {
        bool is_artifact = false;
        std::string key;
        std::string server;
        std::string token;
        std::string space_id;
        std::string chat_id;
        bool is_group = false;
        std::string artifact_id;
        std::string url;
    };

    void enqueue(Command cmd);
    void worker_loop();
    void voice_loop();
    void image_loop();
    void thread_sse_loop();
    void notify_sse_loop();

    void sync_device_bridge_now(const std::string &server,
                                const std::string &token,
                                const std::string &user_id,
                                bool force_reconnect);
    void put_image_cache_locked(const std::string &key, ImageCacheEntry entry);

    std::vector<std::string> build_headers(const std::string &token,
                                           const std::string &space_id,
                                           const std::string &lang) const;
    bool rpc_post(const std::string &server,
                  const std::string &token,
                  const std::string &space_id,
                  const std::string &path,
                  const std::string &input_json_str,
                  std::string &out_body,
                  long &out_status,
                  std::string &out_err,
                  size_t max_body_bytes = 2u * 1024u * 1024u,
                  long total_timeout_ms = 20000);

    void handle_auth_rejected_locked();
    void do_bootstrap(const std::string &server, const std::string &token);
    void do_load_roster(const std::string &server, const std::string &token, const std::string &space_id);
    void do_load_thread(const std::string &server,
                        const std::string &token,
                        const std::string &space_id,
                        const std::string &chat_id,
                        bool is_group);
    void do_mark_read(const std::string &server,
                      const std::string &token,
                      const std::string &space_id,
                      const std::string &chat_id,
                      bool is_group);
    void do_transcribe_wav(const std::string &server,
                           const std::string &token,
                           const std::string &space_id,
                           const std::string &lang,
                           const std::vector<uint8_t> &wav,
                           bool auto_send);
    void maybe_trigger_auto_speak_locked();
    void enqueue_speak_locked(const std::string &text, const std::string &bot_id, const std::string &message_id);
    void stop_speaking_locked();
    void bump_revision_locked();
    void bump_stream_epochs_locked();

    std::string config_path_;
    mutable std::mutex mutex_;
    std::condition_variable cmd_cv_;
    std::condition_variable sse_cv_;
    std::condition_variable voice_cv_;
    std::condition_variable image_cv_;

    ClientConfig config_;
    ClientSnapshot state_;
    std::deque<Command> queue_;
    std::deque<SpeakTask> speak_queue_;
    std::deque<ImageTask> image_queue_;
    std::map<std::string, ImageCacheEntry> image_cache_;
    std::list<std::string> image_lru_;

    std::string pending_send_nonce_;
    std::atomic<bool> stop_{false};
    std::atomic<uint64_t> thread_sse_epoch_{1};
    std::atomic<uint64_t> notify_sse_epoch_{1};
    std::atomic<uint64_t> voice_epoch_{1};

    bool thread_sse_wanted_ = false;
    bool notify_sse_wanted_ = false;
    std::string sse_space_id_;
    std::string sse_chat_id_;
    bool sse_chat_is_group_ = false;
    int64_t sse_cursor_ = -1;

    // Auto-speak seed tracking (mirrors Rakazo mobile auto-speak.ts)
    std::string last_spoken_chat_id_;
    std::string last_spoken_msg_id_;

    AudioPlayer audio_player_;
    AudioRecorder audio_recorder_;
    std::unique_ptr<UserDeviceBridge> device_bridge_;

    std::thread worker_thread_;
    std::thread voice_thread_;
    std::thread image_thread_;
    std::thread thread_sse_thread_;
    std::thread notify_sse_thread_;
    bool started_ = false;
};

}  // namespace rakazo
