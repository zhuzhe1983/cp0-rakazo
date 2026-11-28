#pragma once

#include <atomic>
#include <cstdint>
#include <mutex>
#include <string>
#include <sys/types.h>
#include <vector>

namespace rakazo {

// Repair streaming WAV headers, pick best channel if stereo, remove DC offset,
// suppress startup ADC pop clicks, auto-gain normalize quiet MEMS mic captures
// (e.g. ES8389 DMIC), and emit clean 16-bit mono PCM WAV. Returns post-gain AC RMS.
float process_and_measure_wav(std::vector<uint8_t> &wav);

class AudioPlayer {
public:
    AudioPlayer();
    ~AudioPlayer();

    // Blocking playback of audio bytes (audio/mpeg, audio/wav, audio/ogg, etc.).
    // Immediately interruptible from another thread via stop().
    bool play_bytes(const std::string &bytes, const std::string &mime_type, std::string &out_error);

    // Interrupt any active playback immediately.
    void stop();
    bool is_playing() const { return playing_.load(); }

private:
    void kill_active_child_locked();

    mutable std::mutex mutex_;
    pid_t active_pid_ = -1;
    std::atomic<bool> playing_{false};
    std::atomic<bool> stop_requested_{false};
};

class AudioRecorder {
public:
    AudioRecorder();
    ~AudioRecorder();

    // Start recording 16 kHz mono 16-bit WAV audio.
    // mic_source: "AMIC" (onboard ES8389 mic, default on CardputerZero) or "DMIC".
    bool start(const std::string &mic_source, std::string &out_error);

    // Stop recording gracefully so the WAV header flushes, read bytes, and compute PCM RMS.
    bool stop_and_read(std::vector<uint8_t> &out_wav, float &out_rms, std::string &out_error);

    // Abort active recording and delete temporary file.
    void cancel();

    bool is_recording() const { return recording_.load(); }
    uint64_t started_ms() const { return started_ms_.load(); }

private:
    void stop_child_gracefully_locked(int initial_sig, int wait_ms);
    void cleanup_temp_file_locked();

    mutable std::mutex mutex_;
    pid_t active_pid_ = -1;
    std::string temp_path_;
    std::atomic<bool> recording_{false};
    std::atomic<uint64_t> started_ms_{0};
};

}  // namespace rakazo
