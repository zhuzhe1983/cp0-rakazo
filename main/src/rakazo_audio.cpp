#include "rakazo_audio.h"

#include <fcntl.h>
#include <signal.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <thread>

namespace rakazo {
namespace {

uint64_t steady_now_ms() {
    auto now = std::chrono::steady_clock::now().time_since_epoch();
    return static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(now).count());
}

std::string find_in_path(const char *cmd) {
    if (!cmd || !cmd[0]) return {};
    if (std::strchr(cmd, '/')) {
        return (::access(cmd, X_OK) == 0) ? std::string(cmd) : std::string();
    }
    const char *path_env = std::getenv("PATH");
    if (!path_env || !path_env[0]) {
        path_env = "/usr/local/bin:/usr/bin:/bin:/opt/homebrew/bin";
    }
    std::string paths(path_env);
    size_t pos = 0;
    while (pos <= paths.size()) {
        size_t sep = paths.find(':', pos);
        std::string dir = (sep == std::string::npos) ? paths.substr(pos) : paths.substr(pos, sep - pos);
        if (!dir.empty()) {
            std::string full = dir + "/" + cmd;
            if (::access(full.c_str(), X_OK) == 0) return full;
        }
        if (sep == std::string::npos) break;
        pos = sep + 1;
    }
    return {};
}

std::string create_temp_file(const char *prefix, const char *suffix) {
    char tmpl[128];
    std::snprintf(tmpl, sizeof(tmpl), "/tmp/%sXXXXXX", prefix);
    int fd = ::mkstemp(tmpl);
    if (fd < 0) return {};
    ::fchmod(fd, 0600);
    ::close(fd);
    std::string base(tmpl);
    if (suffix && suffix[0]) {
        std::string renamed = base + suffix;
        if (::rename(base.c_str(), renamed.c_str()) == 0) {
            return renamed;
        }
    }
    return base;
}

void ensure_runtime_env_in_child() {
#ifdef __linux__
    const char *xdg = std::getenv("XDG_RUNTIME_DIR");
    if (!xdg || !xdg[0]) {
        char buf[64];
        std::snprintf(buf, sizeof(buf), "/run/user/%u", static_cast<unsigned>(::getuid()));
        struct stat st {};
        if (::stat(buf, &st) == 0 && S_ISDIR(st.st_mode)) {
            ::setenv("XDG_RUNTIME_DIR", buf, 1);
        }
    }
#endif
}

pid_t spawn_argv(const std::vector<std::string> &args) {
    if (args.empty()) return -1;
    std::vector<char *> argv;
    argv.reserve(args.size() + 1);
    for (const auto &a : args) {
        argv.push_back(const_cast<char *>(a.c_str()));
    }
    argv.push_back(nullptr);

    pid_t pid = ::fork();
    if (pid < 0) return -1;
    if (pid == 0) {
        ::setpgid(0, 0);
        ensure_runtime_env_in_child();
        int devnull = ::open("/dev/null", O_RDWR);
        if (devnull >= 0) {
            ::dup2(devnull, STDIN_FILENO);
            ::dup2(devnull, STDOUT_FILENO);
            ::dup2(devnull, STDERR_FILENO);
            if (devnull > 2) ::close(devnull);
        }
        ::execvp(argv[0], argv.data());
        ::_exit(127);
    }
    ::setpgid(pid, pid);
    return pid;
}

#ifndef __APPLE__
int run_argv_quick(const std::vector<std::string> &args, int timeout_ms) {
    pid_t pid = spawn_argv(args);
    if (pid < 0) return -1;
    int waited = 0;
    int status = 0;
    while (waited < timeout_ms) {
        pid_t r = ::waitpid(pid, &status, WNOHANG);
        if (r == pid) {
            return WIFEXITED(status) ? WEXITSTATUS(status) : -1;
        }
        if (r < 0) return -1;
        std::this_thread::sleep_for(std::chrono::milliseconds(15));
        waited += 15;
    }
    ::kill(-pid, SIGKILL);
    ::waitpid(pid, &status, 0);
    return -1;
}
#endif

bool is_wav_bytes(const std::string &bytes, const std::string &mime_type) {
    if (bytes.size() >= 12 && std::memcmp(bytes.data(), "RIFF", 4) == 0 &&
        std::memcmp(bytes.data() + 8, "WAVE", 4) == 0) {
        return true;
    }
    return mime_type.find("wav") != std::string::npos;
}

const char *extension_for_audio(const std::string &bytes, const std::string &mime_type) {
    if (is_wav_bytes(bytes, mime_type)) return ".wav";
    if (mime_type.find("ogg") != std::string::npos || mime_type.find("opus") != std::string::npos) return ".ogg";
    if (mime_type.find("mp4") != std::string::npos || mime_type.find("m4a") != std::string::npos) return ".m4a";
    return ".mp3";
}

#ifdef __linux__
std::string detect_es8389_card_index() {
    char link_buf[128] = {};
    ssize_t n = ::readlink("/proc/asound/ES8389Audio", link_buf, sizeof(link_buf) - 1);
    if (n > 0) {
        link_buf[n] = '\0';
        std::string target(link_buf);
        const std::string prefix = "card";
        size_t pos = target.rfind(prefix);
        if (pos != std::string::npos && pos + prefix.size() < target.size()) {
            std::string idx = target.substr(pos + prefix.size());
            bool all_digits = !idx.empty();
            for (char ch : idx) {
                if (ch < '0' || ch > '9') {
                    all_digits = false;
                    break;
                }
            }
            if (all_digits) return idx;
        }
    }
    return "1";
}

bool has_pulse_socket() {
    const char *xdg = std::getenv("XDG_RUNTIME_DIR");
    std::string dir;
    if (xdg && xdg[0]) {
        dir = xdg;
    } else {
        char buf[64];
        std::snprintf(buf, sizeof(buf), "/run/user/%u", static_cast<unsigned>(::getuid()));
        dir = buf;
    }
    struct stat st {};
    std::string pulse_sock = dir + "/pulse/native";
    if (::stat(pulse_sock.c_str(), &st) == 0) return true;
    const char *ps = std::getenv("PULSE_SERVER");
    return ps && ps[0];
}

void configure_es8389_mic(const std::string &mic_source) {
    struct stat st {};
    if (::stat("/proc/asound/ES8389Audio", &st) != 0) return;
    std::string card = detect_es8389_card_index();
    std::string amixer = find_in_path("amixer");
    if (!amixer.empty()) {
        const bool use_dmic = (mic_source == "DMIC");
        const std::string mode = use_dmic ? "DMIC" : "AMIC";
        const std::string adc_vol = use_dmic ? "255" : "230";
        const std::string pga_vol = use_dmic ? "14" : "12";
        run_argv_quick({amixer, "-q", "-c", card, "set", "Mic Jack", "on"}, 800);
        run_argv_quick({amixer, "-q", "-c", card, "set", "ADC MUX", mode}, 800);
        run_argv_quick({amixer, "-q", "-c", card, "set", "ALC", "ALC OFF"}, 800);
        run_argv_quick({amixer, "-q", "-c", card, "set", "ADCL", adc_vol}, 800);
        run_argv_quick({amixer, "-q", "-c", card, "set", "ADCR", adc_vol}, 800);
        run_argv_quick({amixer, "-q", "-c", card, "set", "ADCL PGA", pga_vol}, 800);
        run_argv_quick({amixer, "-q", "-c", card, "set", "ADCR PGA", pga_vol}, 800);
        run_argv_quick({amixer, "-q", "-c", card, "set", "ADC OSR", "255"}, 800);
    }
    std::string pactl = find_in_path("pactl");
    if (!pactl.empty()) {
        run_argv_quick({pactl, "set-source-mute", "@DEFAULT_SOURCE@", "0"}, 800);
        run_argv_quick({pactl, "set-source-volume", "@DEFAULT_SOURCE@", "100%"}, 800);
    }
}
#endif

uint16_t read_le16(const uint8_t *p) {
    return static_cast<uint16_t>(p[0]) | (static_cast<uint16_t>(p[1]) << 8);
}

uint32_t read_le32(const uint8_t *p) {
    return static_cast<uint32_t>(p[0]) |
           (static_cast<uint32_t>(p[1]) << 8) |
           (static_cast<uint32_t>(p[2]) << 16) |
           (static_cast<uint32_t>(p[3]) << 24);
}

void write_le16(uint8_t *p, uint16_t v) {
    p[0] = static_cast<uint8_t>(v & 0xFFu);
    p[1] = static_cast<uint8_t>((v >> 8) & 0xFFu);
}

void write_le32(uint8_t *p, uint32_t v) {
    p[0] = static_cast<uint8_t>(v & 0xFFu);
    p[1] = static_cast<uint8_t>((v >> 8) & 0xFFu);
    p[2] = static_cast<uint8_t>((v >> 16) & 0xFFu);
    p[3] = static_cast<uint8_t>((v >> 24) & 0xFFu);
}

}  // namespace

float process_and_measure_wav(std::vector<uint8_t> &wav) {
    if (wav.size() <= 44) return 0.0f;
    size_t offset = 44;
    size_t data_len = wav.size() - 44;
    uint16_t audio_fmt = 1;
    uint16_t channels = 1;
    uint32_t sample_rate = 16000;
    uint16_t bits_per_sample = 16;

    if (std::memcmp(wav.data(), "RIFF", 4) == 0 && std::memcmp(wav.data() + 8, "WAVE", 4) == 0) {
        size_t pos = 12;
        while (pos + 8 <= wav.size()) {
            uint32_t sz = read_le32(wav.data() + pos + 4);
            if (std::memcmp(wav.data() + pos, "fmt ", 4) == 0 && pos + 8 + 16 <= wav.size()) {
                const uint8_t *fp = wav.data() + pos + 8;
                audio_fmt = read_le16(fp + 0);
                channels = read_le16(fp + 2);
                sample_rate = read_le32(fp + 4);
                bits_per_sample = read_le16(fp + 14);
            } else if (std::memcmp(wav.data() + pos, "data", 4) == 0) {
                offset = pos + 8;
                size_t avail = wav.size() - offset;
                // Handle unpatched streaming WAV headers (sz == 0 or 0xFFFFFFFF)
                data_len = (sz == 0 || sz > avail) ? avail : static_cast<size_t>(sz);
                break;
            }
            if (sz == 0 || pos + 8u + sz > wav.size()) break;
            pos += 8u + sz + (sz & 1u);
        }
    }

    if (audio_fmt != 1 || bits_per_sample != 16 || (channels != 1 && channels != 2)) {
        return 0.05f;
    }
    if (sample_rate < 4000 || sample_rate > 96000) {
        sample_rate = 16000;
    }

    const size_t frame_bytes = static_cast<size_t>(channels) * 2u;
    const size_t frames = data_len / frame_bytes;
    if (frames == 0) return 0.0f;

    // Skip the first ~80ms when measuring if clip is > 200ms, so an ES8389
    // ADC-open transient pop doesn't skew DC offset, RMS, or normalization.
    const size_t skip_samples = static_cast<size_t>(sample_rate / 12u);  // ~83ms
    const size_t skip = (frames > skip_samples * 3u) ? skip_samples : 0u;

    struct ChanStats {
        double mean = 0.0;
        double ac_rms = 0.0;
        double peak = 0.0;
    };
    auto analyze_channel = [&](size_t ch) -> ChanStats {
        ChanStats st;
        double sum = 0.0;
        for (size_t i = skip; i < frames; ++i) {
            int16_t s = static_cast<int16_t>(read_le16(wav.data() + offset + i * frame_bytes + ch * 2u));
            sum += static_cast<double>(s);
        }
        const double denom = static_cast<double>(frames - skip);
        st.mean = sum / denom;

        double sum_sq = 0.0;
        double peak = 0.0;
        for (size_t i = skip; i < frames; ++i) {
            int16_t s = static_cast<int16_t>(read_le16(wav.data() + offset + i * frame_bytes + ch * 2u));
            double v = (static_cast<double>(s) - st.mean) / 32768.0;
            sum_sq += v * v;
            double av = std::fabs(v);
            if (av > peak) peak = av;
        }
        st.ac_rms = std::sqrt(sum_sq / denom);
        st.peak = peak;
        return st;
    };

    size_t best_ch = 0;
    ChanStats stats = analyze_channel(0);
    if (channels == 2) {
        ChanStats right = analyze_channel(1);
        if (right.ac_rms > stats.ac_rms) {
            best_ch = 1;
            stats = right;
        }
    }

    // Auto-gain normalize quiet MEMS mic captures (e.g. ES8389 DMIC raw 3-25 counts)
    // targeting ~0.18 RMS (-15 dBFS) while keeping peak <= 0.88 and max gain <= 256x.
    double gain = 1.0;
    bool boosted = false;
    if (stats.ac_rms > 0.00001 && stats.peak > 0.00002) {
        if (stats.ac_rms < 0.14) {
            gain = std::min({256.0, 0.18 / stats.ac_rms, 0.88 / stats.peak});
            if (gain < 1.0) gain = 1.0;
        }
        boosted = true;
    }

    // Always emit a clean standard 44-byte 16-bit mono PCM WAV.
    const size_t out_data_bytes = frames * 2u;
    std::vector<uint8_t> out(44u + out_data_bytes, 0);
    std::memcpy(out.data() + 0, "RIFF", 4);
    write_le32(out.data() + 4, static_cast<uint32_t>(36u + out_data_bytes));
    std::memcpy(out.data() + 8, "WAVE", 4);
    std::memcpy(out.data() + 12, "fmt ", 4);
    write_le32(out.data() + 16, 16u);
    write_le16(out.data() + 20, 1u);                        // PCM
    write_le16(out.data() + 22, 1u);                        // Mono
    write_le32(out.data() + 24, sample_rate);
    write_le32(out.data() + 28, sample_rate * 2u);          // ByteRate
    write_le16(out.data() + 32, 2u);                        // BlockAlign
    write_le16(out.data() + 34, 16u);                       // BitsPerSample
    std::memcpy(out.data() + 36, "data", 4);
    write_le32(out.data() + 40, static_cast<uint32_t>(out_data_bytes));

    const size_t fade_samples = static_cast<size_t>(sample_rate / 16u);  // ~62ms
    const size_t fade = (frames > fade_samples * 3u) ? fade_samples : 0u;
    for (size_t i = 0; i < frames; ++i) {
        int16_t s = static_cast<int16_t>(read_le16(wav.data() + offset + i * frame_bytes + best_ch * 2u));
        double v = ((static_cast<double>(s) - stats.mean) / 32768.0) * gain;
        if (i < fade) {
            v *= static_cast<double>(i) / static_cast<double>(fade);
        }
        if (v > 0.98) v = 0.98;
        if (v < -0.98) v = -0.98;
        int16_t out_s = static_cast<int16_t>(std::lround(v * 32767.0));
        write_le16(out.data() + 44u + i * 2u, static_cast<uint16_t>(out_s));
    }

    wav.swap(out);
    return static_cast<float>(boosted ? (stats.ac_rms * gain) : stats.ac_rms);
}

AudioPlayer::AudioPlayer() = default;

AudioPlayer::~AudioPlayer() {
    stop();
}

void AudioPlayer::kill_active_child_locked() {
    if (active_pid_ > 0) {
        ::kill(-active_pid_, SIGTERM);
        int status = 0;
        for (int i = 0; i < 15; ++i) {
            pid_t r = ::waitpid(active_pid_, &status, WNOHANG);
            if (r == active_pid_ || r < 0) {
                active_pid_ = -1;
                return;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(15));
        }
        ::kill(-active_pid_, SIGKILL);
        ::waitpid(active_pid_, &status, 0);
        active_pid_ = -1;
    }
}

void AudioPlayer::stop() {
    stop_requested_.store(true);
    std::lock_guard<std::mutex> lk(mutex_);
    kill_active_child_locked();
    playing_.store(false);
}

bool AudioPlayer::play_bytes(const std::string &bytes, const std::string &mime_type, std::string &out_error) {
    out_error.clear();
    if (bytes.empty()) {
        out_error = "Empty audio clip";
        return false;
    }
    stop_requested_.store(false);

    std::string in_path = create_temp_file("rakazo-tts-", extension_for_audio(bytes, mime_type));
    if (in_path.empty()) {
        out_error = "Unable to allocate temp audio file";
        return false;
    }
    {
        std::ofstream ofs(in_path, std::ios::binary | std::ios::trunc);
        ofs.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
        if (!ofs.good()) {
            ::unlink(in_path.c_str());
            out_error = "Failed to write audio buffer";
            return false;
        }
    }

    std::string wav_path;
    auto cleanup = [&]() {
        if (!in_path.empty()) ::unlink(in_path.c_str());
        if (!wav_path.empty()) ::unlink(wav_path.c_str());
    };

    std::vector<std::string> play_cmd;
#ifdef __APPLE__
    std::string afplay = find_in_path("afplay");
    if (!afplay.empty()) {
        play_cmd = {afplay, in_path};
    }
#else
    bool wav_input = is_wav_bytes(bytes, mime_type);
    std::string play_target = in_path;
    std::string paplay = find_in_path("paplay");
    std::string pw_play = find_in_path("pw-play");
    std::string aplay = find_in_path("aplay");
    std::string ffmpeg = find_in_path("ffmpeg");
    std::string ffplay = find_in_path("ffplay");

    if (!wav_input && (!paplay.empty() || !pw_play.empty() || !aplay.empty()) && !ffmpeg.empty()) {
        wav_path = create_temp_file("rakazo-wav-", ".wav");
        if (!wav_path.empty()) {
            int rc = run_argv_quick({ffmpeg, "-v", "error", "-y", "-i", in_path, "-f", "wav", wav_path}, 15000);
            if (rc == 0 && !stop_requested_.load()) {
                play_target = wav_path;
                wav_input = true;
            }
        }
    }

    if (stop_requested_.load()) {
        cleanup();
        return false;
    }

    if (wav_input && !paplay.empty()) {
        play_cmd = {paplay, play_target};
    } else if (wav_input && !pw_play.empty()) {
        play_cmd = {pw_play, play_target};
    } else if (wav_input && !aplay.empty()) {
        play_cmd = {aplay, "-q", play_target};
    } else if (!ffplay.empty()) {
        play_cmd = {ffplay, "-nodisp", "-autoexit", "-loglevel", "error", in_path};
    }
#endif

    if (play_cmd.empty()) {
        cleanup();
        out_error = "No audio player available";
        return false;
    }

    pid_t pid = -1;
    {
        std::lock_guard<std::mutex> lk(mutex_);
        if (stop_requested_.load()) {
            cleanup();
            return false;
        }
        pid = spawn_argv(play_cmd);
        if (pid < 0) {
            cleanup();
            out_error = "Failed to spawn audio player";
            return false;
        }
        active_pid_ = pid;
        playing_.store(true);
    }

    int status = 0;
    bool ok = false;
    while (true) {
        if (stop_requested_.load()) {
            std::lock_guard<std::mutex> lk(mutex_);
            kill_active_child_locked();
            break;
        }
        pid_t r = ::waitpid(pid, &status, WNOHANG);
        if (r == pid) {
            ok = WIFEXITED(status) && (WEXITSTATUS(status) == 0);
            std::lock_guard<std::mutex> lk(mutex_);
            if (active_pid_ == pid) active_pid_ = -1;
            break;
        }
        if (r < 0) {
            std::lock_guard<std::mutex> lk(mutex_);
            if (active_pid_ == pid) active_pid_ = -1;
            break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }

    playing_.store(false);
    cleanup();
    if (!ok && !stop_requested_.load() && out_error.empty()) {
        out_error = "Audio playback failed";
    }
    return ok && !stop_requested_.load();
}

AudioRecorder::AudioRecorder() = default;

AudioRecorder::~AudioRecorder() {
    cancel();
}

void AudioRecorder::cleanup_temp_file_locked() {
    if (!temp_path_.empty()) {
        ::unlink(temp_path_.c_str());
        temp_path_.clear();
    }
}

void AudioRecorder::stop_child_gracefully_locked(int initial_sig, int wait_ms) {
    if (active_pid_ <= 0) return;
    ::kill(-active_pid_, initial_sig);
    int waited = 0;
    int status = 0;
    while (waited < wait_ms) {
        pid_t r = ::waitpid(active_pid_, &status, WNOHANG);
        if (r == active_pid_ || r < 0) {
            active_pid_ = -1;
            return;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
        waited += 20;
    }
    ::kill(-active_pid_, SIGTERM);
    for (int i = 0; i < 10; ++i) {
        pid_t r = ::waitpid(active_pid_, &status, WNOHANG);
        if (r == active_pid_ || r < 0) {
            active_pid_ = -1;
            return;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    ::kill(-active_pid_, SIGKILL);
    ::waitpid(active_pid_, &status, 0);
    active_pid_ = -1;
}

bool AudioRecorder::start(const std::string &mic_source, std::string &out_error) {
    out_error.clear();
    std::lock_guard<std::mutex> lk(mutex_);
    if (recording_.load()) {
        stop_child_gracefully_locked(SIGTERM, 400);
        cleanup_temp_file_locked();
        recording_.store(false);
    }

    temp_path_ = create_temp_file("rakazo-rec-", ".wav");
    if (temp_path_.empty()) {
        out_error = "Unable to allocate temp recording file";
        return false;
    }

    std::vector<std::string> cmd;
    std::string ffmpeg = find_in_path("ffmpeg");
#ifdef __APPLE__
    (void)mic_source;
    if (!ffmpeg.empty()) {
        cmd = {ffmpeg, "-v", "error", "-f", "avfoundation", "-i", ":0",
               "-ar", "16000", "-ac", "1", "-t", "30", "-f", "wav", "-y", temp_path_};
    }
#else
    configure_es8389_mic(mic_source);
    const char *forced_alsa = std::getenv("M5_RAKAZO_MIC_ALSA_DEVICE");
    std::string arecord = find_in_path("arecord");
    // Capture stereo (2ch) so single-channel or phase-inverted MEMS DMIC inputs
    // are never cancelled by mono downmix; process_and_measure_wav() selects the
    // strongest channel and converts cleanly to normalized 16 kHz mono WAV.
    if (forced_alsa && forced_alsa[0] && !arecord.empty()) {
        cmd = {arecord, "-q", "-D", std::string(forced_alsa), "-f", "S16_LE",
               "-r", "16000", "-c", "2", "-d", "30", "-t", "wav", temp_path_};
    } else if (!ffmpeg.empty() && has_pulse_socket()) {
        cmd = {ffmpeg, "-v", "error", "-f", "pulse", "-i", "default",
               "-ar", "16000", "-ac", "2", "-t", "30", "-f", "wav", "-y", temp_path_};
    } else if (!arecord.empty()) {
        std::string dev_str = "plughw:" + detect_es8389_card_index() + ",0";
        cmd = {arecord, "-q", "-D", dev_str, "-f", "S16_LE", "-r", "16000",
               "-c", "2", "-d", "30", "-t", "wav", temp_path_};
    } else if (!ffmpeg.empty()) {
        cmd = {ffmpeg, "-v", "error", "-f", "pulse", "-i", "default",
               "-ar", "16000", "-ac", "2", "-t", "30", "-f", "wav", "-y", temp_path_};
    }
#endif

    if (cmd.empty()) {
        cleanup_temp_file_locked();
        out_error = "No microphone recorder available";
        return false;
    }

    pid_t pid = spawn_argv(cmd);
    if (pid < 0) {
        cleanup_temp_file_locked();
        out_error = "Failed to start microphone recorder";
        return false;
    }
    active_pid_ = pid;
    started_ms_.store(steady_now_ms());
    recording_.store(true);
    return true;
}

bool AudioRecorder::stop_and_read(std::vector<uint8_t> &out_wav, float &out_rms, std::string &out_error) {
    out_wav.clear();
    out_rms = 0.0f;
    out_error.clear();

    std::string path;
    {
        std::lock_guard<std::mutex> lk(mutex_);
        if (!recording_.load()) {
            out_error = "Not recording";
            return false;
        }
        // SIGINT lets ffmpeg / arecord flush and finalize the WAV header cleanly.
        stop_child_gracefully_locked(SIGINT, 1600);
        recording_.store(false);
        started_ms_.store(0);
        path = temp_path_;
        temp_path_.clear();
    }

    if (path.empty()) {
        out_error = "Recording missing";
        return false;
    }

    std::ifstream ifs(path, std::ios::binary | std::ios::ate);
    bool ok = false;
    if (ifs.is_open()) {
        std::streamsize sz = ifs.tellg();
        if (sz > 44 && sz <= 4 * 1024 * 1024) {
            ifs.seekg(0, std::ios::beg);
            out_wav.resize(static_cast<size_t>(sz));
            if (ifs.read(reinterpret_cast<char *>(out_wav.data()), sz)) {
                ok = true;
            }
        }
    }
    ::unlink(path.c_str());

    if (!ok || out_wav.size() <= 44) {
        out_wav.clear();
        out_error = "Recording is empty";
        return false;
    }

    out_rms = process_and_measure_wav(out_wav);
    return true;
}

void AudioRecorder::cancel() {
    std::lock_guard<std::mutex> lk(mutex_);
    stop_child_gracefully_locked(SIGTERM, 400);
    cleanup_temp_file_locked();
    recording_.store(false);
    started_ms_.store(0);
}

}  // namespace rakazo
