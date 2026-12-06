#pragma once

#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <sys/types.h>
#include <thread>
#include <vector>

namespace rakazo {

// Remove DC offset, optionally suppress startup ADC pop, apply adaptive AGC up to 256x,
// and emit a clean 44-byte 16-bit mono WAV. Returns post-gain AC RMS.
float normalize_pcm_to_wav(const std::vector<int16_t> &mono_samples,
                           uint32_t sample_rate,
                           std::vector<uint8_t> &out_wav,
                           bool skip_startup_pop = false);

// Repair streaming WAV headers, pick best channel if stereo, remove DC offset,
// suppress startup ADC pop clicks, auto-gain normalize quiet MEMS mic captures
// (e.g. ES8389 AMIC/DMIC), and emit clean 16-bit mono PCM WAV. Returns post-gain AC RMS.
float process_and_measure_wav(std::vector<uint8_t> &wav);

class AudioPlayer {
public:
    class StreamSession {
    public:
        ~StreamSession();
        bool write(const char *data, size_t len);
        bool finish(std::string &out_error);
        void abort();
        bool is_streaming() const { return streaming_pipe_; }

    private:
        friend class AudioPlayer;
        StreamSession(AudioPlayer *owner, std::string mime_type);

        AudioPlayer *owner_ = nullptr;
        std::string mime_type_;
        bool streaming_pipe_ = false;
        int write_fd_ = -1;
        pid_t pgid_ = -1;
        pid_t pid1_ = -1;
        pid_t pid2_ = -1;
        std::string fallback_buf_;
        bool closed_ = false;
        bool aborted_ = false;
    };

    AudioPlayer();
    ~AudioPlayer();

    // Open a low-latency streaming playback pipeline (ffmpeg -> pacat/pw-cat/aplay on Linux)
    // so HTTP audio chunks play immediately as they arrive without waiting for full download.
    std::unique_ptr<StreamSession> open_stream(const std::string &mime_type, std::string &out_error);

    // Blocking playback of complete audio bytes (audio/mpeg, audio/wav, audio/ogg, etc.).
    // Immediately interruptible from another thread via stop().
    bool play_bytes(const std::string &bytes, const std::string &mime_type, std::string &out_error);

    // Interrupt any active playback or streaming session immediately.
    void stop();
    bool is_playing() const { return playing_.load(); }

private:
    friend class StreamSession;
    void kill_active_locked();

    mutable std::mutex mutex_;
    pid_t active_pgid_ = -1;
    pid_t active_pid1_ = -1;
    pid_t active_pid2_ = -1;
    int active_write_fd_ = -1;
    std::atomic<bool> playing_{false};
    std::atomic<bool> stop_requested_{false};
};

class AudioRecorder {
public:
    using ChunkCallback = std::function<void(std::vector<uint8_t> chunk_wav)>;
    using VadEndCallback = std::function<void()>;

    AudioRecorder();
    ~AudioRecorder();

    // Start streaming 16 kHz S16_LE raw PCM capture via stdout pipe (zero WAV-flush stop delay).
    // mic_source: "AMIC" (onboard ES8389 analog mic, default on CardputerZero) or "DMIC".
    // Optional on_phrase_chunk fires mid-utterance on natural pauses so STT runs while speaking.
    // Optional on_vad_end fires automatically after ~1.05s of post-speech silence if auto_endpoint=true.
    bool start(const std::string &mic_source,
               std::string &out_error,
               ChunkCallback on_phrase_chunk = nullptr,
               VadEndCallback on_vad_end = nullptr,
               bool auto_endpoint = false);

    // Immediately stop streaming capture (no 1.6s SIGINT flush wait), normalize ONLY the
    // uncommitted tail PCM into WAV, and report whether earlier phrase chunks were committed.
    bool stop_tail_and_read(std::vector<uint8_t> &out_wav,
                            float &out_rms,
                            bool &out_had_committed,
                            std::string &out_error);

    // Legacy compatibility wrapper (same as stop_tail_and_read).
    bool stop_and_read(std::vector<uint8_t> &out_wav, float &out_rms, std::string &out_error);

    // Abort active recording immediately.
    void cancel();

    bool is_recording() const { return recording_.load(); }
    uint64_t started_ms() const { return started_ms_.load(); }
    float current_level() const { return live_level_.load(); }

private:
    void reader_loop(int read_fd,
                     int channels,
                     ChunkCallback on_phrase_chunk,
                     VadEndCallback on_vad_end,
                     bool auto_endpoint);
    void stop_child_locked();

    mutable std::mutex mutex_;
    pid_t active_pid_ = -1;
    int read_fd_ = -1;
    std::thread reader_thread_;
    std::vector<int16_t> tail_samples_;
    bool had_committed_chunks_ = false;
    bool skip_startup_pop_for_tail_ = true;

    std::atomic<bool> recording_{false};
    std::atomic<bool> stop_reader_{false};
    std::atomic<uint64_t> started_ms_{0};
    std::atomic<float> live_level_{0.0f};
};

}  // namespace rakazo
