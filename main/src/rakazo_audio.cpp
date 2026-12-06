#include "rakazo_audio.h"

#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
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

pid_t spawn_argv_redirect(const std::vector<std::string> &args,
                          int stdin_fd,
                          int stdout_fd,
                          pid_t pgid_override = 0,
                          const std::vector<int> &close_fds = {}) {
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
        ::setpgid(0, pgid_override);
        ensure_runtime_env_in_child();
        int devnull = ::open("/dev/null", O_RDWR);
        if (stdin_fd >= 0) {
            if (stdin_fd != STDIN_FILENO) ::dup2(stdin_fd, STDIN_FILENO);
        } else if (devnull >= 0) {
            ::dup2(devnull, STDIN_FILENO);
        }
        if (stdout_fd >= 0) {
            if (stdout_fd != STDOUT_FILENO) ::dup2(stdout_fd, STDOUT_FILENO);
        } else if (devnull >= 0) {
            ::dup2(devnull, STDOUT_FILENO);
        }
        if (devnull >= 0) {
            ::dup2(devnull, STDERR_FILENO);
            if (devnull > 2) ::close(devnull);
        }
        for (int fd : close_fds) {
            if (fd > 2) ::close(fd);
        }
        if (stdin_fd > 2) ::close(stdin_fd);
        if (stdout_fd > 2) ::close(stdout_fd);
        ::execvp(argv[0], argv.data());
        ::_exit(127);
    }
    ::setpgid(pid, pgid_override > 0 ? pgid_override : pid);
    return pid;
}

pid_t spawn_argv(const std::vector<std::string> &args) {
    return spawn_argv_redirect(args, -1, -1, 0, {});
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

bool is_wav_mime(const std::string &mime_type) {
    return mime_type.find("wav") != std::string::npos;
}

bool is_wav_bytes(const std::string &bytes, const std::string &mime_type) {
    if (bytes.size() >= 12 && std::memcmp(bytes.data(), "RIFF", 4) == 0 &&
        std::memcmp(bytes.data() + 8, "WAVE", 4) == 0) {
        return true;
    }
    return is_wav_mime(mime_type);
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

std::vector<std::string> build_raw_pcm_sink_cmd() {
    std::string pacat = find_in_path("pacat");
    if (!pacat.empty() && has_pulse_socket()) {
        return {pacat, "--playback", "--format=s16le", "--rate=24000", "--channels=1", "--latency-msec=40"};
    }
    std::string pw_cat = find_in_path("pw-cat");
    if (!pw_cat.empty() && has_pulse_socket()) {
        return {pw_cat, "--playback", "--raw", "--format=s16", "--rate=24000", "--channels=1", "-"};
    }
    std::string aplay = find_in_path("aplay");
    if (!aplay.empty()) {
        return {aplay, "-q", "-t", "raw", "-f", "S16_LE", "-r", "24000", "-c", "1", "-"};
    }
    if (!pacat.empty()) {
        return {pacat, "--playback", "--format=s16le", "--rate=24000", "--channels=1", "--latency-msec=40"};
    }
    return {};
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

void reap_or_kill_pid(pid_t &pid, pid_t pgid, int max_wait_ms) {
    if (pid <= 0) return;
    int status = 0;
    int waited = 0;
    while (waited < max_wait_ms) {
        pid_t r = ::waitpid(pid, &status, WNOHANG);
        if (r == pid || r < 0) {
            pid = -1;
            return;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(15));
        waited += 15;
    }
    if (pgid > 0) ::kill(-pgid, SIGKILL);
    else ::kill(pid, SIGKILL);
    ::waitpid(pid, &status, 0);
    pid = -1;
}

}  // namespace

float normalize_pcm_to_wav(const std::vector<int16_t> &mono_samples,
                           uint32_t sample_rate,
                           std::vector<uint8_t> &out_wav,
                           bool skip_startup_pop) {
    out_wav.clear();
    const size_t frames = mono_samples.size();
    if (frames == 0) return 0.0f;
    if (sample_rate < 4000 || sample_rate > 96000) sample_rate = 16000;

    const size_t skip_samples = skip_startup_pop ? static_cast<size_t>(sample_rate / 12u) : 0u;
    const size_t skip = (frames > skip_samples * 3u) ? skip_samples : 0u;
    const double denom = static_cast<double>(frames - skip);

    double sum = 0.0;
    for (size_t i = skip; i < frames; ++i) sum += static_cast<double>(mono_samples[i]);
    const double mean = sum / denom;

    double sum_sq = 0.0;
    double peak = 0.0;
    for (size_t i = skip; i < frames; ++i) {
        double v = (static_cast<double>(mono_samples[i]) - mean) / 32768.0;
        sum_sq += v * v;
        double av = std::fabs(v);
        if (av > peak) peak = av;
    }
    const double ac_rms = std::sqrt(sum_sq / denom);

    double gain = 1.0;
    bool boosted = false;
    if (ac_rms > 0.00001 && peak > 0.00002) {
        if (ac_rms < 0.14) {
            gain = std::min({256.0, 0.18 / ac_rms, 0.88 / peak});
            if (gain < 1.0) gain = 1.0;
        }
        boosted = true;
    }

    const size_t out_data_bytes = frames * 2u;
    out_wav.assign(44u + out_data_bytes, 0);
    std::memcpy(out_wav.data() + 0, "RIFF", 4);
    write_le32(out_wav.data() + 4, static_cast<uint32_t>(36u + out_data_bytes));
    std::memcpy(out_wav.data() + 8, "WAVE", 4);
    std::memcpy(out_wav.data() + 12, "fmt ", 4);
    write_le32(out_wav.data() + 16, 16u);
    write_le16(out_wav.data() + 20, 1u);
    write_le16(out_wav.data() + 22, 1u);
    write_le32(out_wav.data() + 24, sample_rate);
    write_le32(out_wav.data() + 28, sample_rate * 2u);
    write_le16(out_wav.data() + 32, 2u);
    write_le16(out_wav.data() + 34, 16u);
    std::memcpy(out_wav.data() + 36, "data", 4);
    write_le32(out_wav.data() + 40, static_cast<uint32_t>(out_data_bytes));

    const size_t fade_samples = skip_startup_pop ? static_cast<size_t>(sample_rate / 16u)
                                                 : std::min<size_t>(160u, frames / 8u);
    const size_t fade = (frames > fade_samples * 3u) ? fade_samples : 0u;
    for (size_t i = 0; i < frames; ++i) {
        double v = ((static_cast<double>(mono_samples[i]) - mean) / 32768.0) * gain;
        if (i < fade) v *= static_cast<double>(i) / static_cast<double>(fade);
        if (v > 0.98) v = 0.98;
        if (v < -0.98) v = -0.98;
        int16_t out_s = static_cast<int16_t>(std::lround(v * 32767.0));
        write_le16(out_wav.data() + 44u + i * 2u, static_cast<uint16_t>(out_s));
    }
    return static_cast<float>(boosted ? (ac_rms * gain) : ac_rms);
}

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
    if (sample_rate < 4000 || sample_rate > 96000) sample_rate = 16000;

    const size_t frame_bytes = static_cast<size_t>(channels) * 2u;
    const size_t frames = data_len / frame_bytes;
    if (frames == 0) return 0.0f;

    const size_t skip_samples = static_cast<size_t>(sample_rate / 12u);
    const size_t skip = (frames > skip_samples * 3u) ? skip_samples : 0u;

    auto chan_ac_rms = [&](size_t ch) -> double {
        double sum = 0.0;
        for (size_t i = skip; i < frames; ++i) {
            sum += static_cast<double>(static_cast<int16_t>(read_le16(wav.data() + offset + i * frame_bytes + ch * 2u)));
        }
        double denom = static_cast<double>(frames - skip);
        double mean = sum / denom;
        double sum_sq = 0.0;
        for (size_t i = skip; i < frames; ++i) {
            double v = (static_cast<double>(static_cast<int16_t>(read_le16(wav.data() + offset + i * frame_bytes + ch * 2u))) - mean) / 32768.0;
            sum_sq += v * v;
        }
        return std::sqrt(sum_sq / denom);
    };

    size_t best_ch = 0;
    if (channels == 2 && chan_ac_rms(1) > chan_ac_rms(0)) best_ch = 1;

    std::vector<int16_t> mono(frames);
    for (size_t i = 0; i < frames; ++i) {
        mono[i] = static_cast<int16_t>(read_le16(wav.data() + offset + i * frame_bytes + best_ch * 2u));
    }
    std::vector<uint8_t> out;
    float rms = normalize_pcm_to_wav(mono, sample_rate, out, true);
    wav.swap(out);
    return rms;
}

// ------------------------------------------------------------------ AudioPlayer

AudioPlayer::AudioPlayer() {
    ::signal(SIGPIPE, SIG_IGN);
}

AudioPlayer::~AudioPlayer() {
    stop();
}

void AudioPlayer::kill_active_locked() {
    if (active_write_fd_ >= 0) {
        ::close(active_write_fd_);
        active_write_fd_ = -1;
    }
    if (active_pgid_ > 0) {
        ::kill(-active_pgid_, SIGTERM);
    }
    reap_or_kill_pid(active_pid1_, active_pgid_, 180);
    reap_or_kill_pid(active_pid2_, active_pgid_, 180);
    active_pgid_ = -1;
}

void AudioPlayer::stop() {
    stop_requested_.store(true);
    std::lock_guard<std::mutex> lk(mutex_);
    kill_active_locked();
    playing_.store(false);
}

AudioPlayer::StreamSession::StreamSession(AudioPlayer *owner, std::string mime_type)
    : owner_(owner), mime_type_(std::move(mime_type)) {}

AudioPlayer::StreamSession::~StreamSession() {
    if (!closed_) abort();
}

bool AudioPlayer::StreamSession::write(const char *data, size_t len) {
    if (closed_ || aborted_ || !data || len == 0) return !aborted_;
    if (owner_ && owner_->stop_requested_.load()) {
        abort();
        return false;
    }
    if (!streaming_pipe_) {
        fallback_buf_.append(data, len);
        return true;
    }
    size_t off = 0;
    while (off < len) {
        if (owner_ && owner_->stop_requested_.load()) {
            abort();
            return false;
        }
        int fd = write_fd_;
        if (fd < 0) return false;
        ssize_t n = ::write(fd, data + off, len - off);
        if (n > 0) {
            off += static_cast<size_t>(n);
        } else if (n < 0 && errno == EINTR) {
            continue;
        } else {
            return false;
        }
    }
    return true;
}

bool AudioPlayer::StreamSession::finish(std::string &out_error) {
    out_error.clear();
    if (closed_) return !aborted_;
    closed_ = true;

    if (!streaming_pipe_) {
        if (aborted_ || (owner_ && owner_->stop_requested_.load())) return false;
        if (fallback_buf_.empty()) return true;
        return owner_ ? owner_->play_bytes(fallback_buf_, mime_type_, out_error) : false;
    }

    if (write_fd_ >= 0) {
        {
            std::lock_guard<std::mutex> lk(owner_->mutex_);
            if (owner_->active_write_fd_ == write_fd_) owner_->active_write_fd_ = -1;
        }
        ::close(write_fd_);
        write_fd_ = -1;
    }

    auto wait_pid_interruptible = [&](pid_t &pid) -> bool {
        if (pid <= 0) return true;
        int status = 0;
        while (true) {
            if (owner_->stop_requested_.load()) {
                std::lock_guard<std::mutex> lk(owner_->mutex_);
                owner_->kill_active_locked();
                pid = -1;
                return false;
            }
            pid_t r = ::waitpid(pid, &status, WNOHANG);
            if (r == pid) {
                pid = -1;
                return WIFEXITED(status) && (WEXITSTATUS(status) == 0);
            }
            if (r < 0) {
                pid = -1;
                return true;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(15));
        }
    };

    bool ok1 = wait_pid_interruptible(pid1_);
    bool ok2 = wait_pid_interruptible(pid2_);
    {
        std::lock_guard<std::mutex> lk(owner_->mutex_);
        if (owner_->active_pgid_ == pgid_) {
            owner_->active_pgid_ = -1;
            owner_->active_pid1_ = -1;
            owner_->active_pid2_ = -1;
            owner_->active_write_fd_ = -1;
        }
    }
    owner_->playing_.store(false);
    if (!ok2 && !owner_->stop_requested_.load()) {
        out_error = "Streaming audio playback failed";
        return false;
    }
    (void)ok1;
    return !owner_->stop_requested_.load();
}

void AudioPlayer::StreamSession::abort() {
    aborted_ = true;
    closed_ = true;
    fallback_buf_.clear();
    if (!streaming_pipe_ || !owner_) return;
    std::lock_guard<std::mutex> lk(owner_->mutex_);
    if (write_fd_ >= 0) {
        if (owner_->active_write_fd_ == write_fd_) owner_->active_write_fd_ = -1;
        ::close(write_fd_);
        write_fd_ = -1;
    }
    if (pgid_ > 0) ::kill(-pgid_, SIGTERM);
    reap_or_kill_pid(pid1_, pgid_, 150);
    reap_or_kill_pid(pid2_, pgid_, 150);
    if (owner_->active_pgid_ == pgid_) {
        owner_->active_pgid_ = -1;
        owner_->active_pid1_ = -1;
        owner_->active_pid2_ = -1;
        owner_->active_write_fd_ = -1;
    }
    pgid_ = -1;
    owner_->playing_.store(false);
}

std::unique_ptr<AudioPlayer::StreamSession> AudioPlayer::open_stream(const std::string &mime_type,
                                                                     std::string &out_error) {
    out_error.clear();
    stop_requested_.store(false);
    std::unique_ptr<StreamSession> sess(new StreamSession(this, mime_type));

#ifdef __linux__
    std::string ffmpeg = find_in_path("ffmpeg");
    auto sink_cmd = build_raw_pcm_sink_cmd();
    if (!ffmpeg.empty() && !sink_cmd.empty()) {
        int in_pipe[2] = {-1, -1};
        int pcm_pipe[2] = {-1, -1};
        if (::pipe(in_pipe) == 0 && ::pipe(pcm_pipe) == 0) {
            std::string low_mime = mime_type;
            for (char &ch : low_mime) ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
            std::string in_fmt;
            if (low_mime.find("mpeg") != std::string::npos || low_mime.find("mp3") != std::string::npos) {
                in_fmt = "mp3";
            } else if (low_mime.find("ogg") != std::string::npos || low_mime.find("opus") != std::string::npos) {
                in_fmt = "ogg";
            }
            std::vector<std::string> dec_cmd = {
                ffmpeg, "-v", "error", "-fflags", "+nobuffer", "-flags", "low_delay",
                "-analyzeduration", in_fmt.empty() ? "16000" : "0",
                "-probesize", in_fmt.empty() ? "16384" : "4096",
            };
            if (!in_fmt.empty()) {
                dec_cmd.push_back("-f");
                dec_cmd.push_back(in_fmt);
            }
            dec_cmd.insert(dec_cmd.end(), {"-i", "pipe:0", "-f", "s16le", "-ar", "24000", "-ac", "1", "pipe:1"});
            std::lock_guard<std::mutex> lk(mutex_);
            if (stop_requested_.load()) {
                ::close(in_pipe[0]); ::close(in_pipe[1]);
                ::close(pcm_pipe[0]); ::close(pcm_pipe[1]);
                return nullptr;
            }
            kill_active_locked();
            pid_t p1 = spawn_argv_redirect(dec_cmd, in_pipe[0], pcm_pipe[1], 0, {in_pipe[1], pcm_pipe[0]});
            pid_t p2 = (p1 > 0) ? spawn_argv_redirect(sink_cmd, pcm_pipe[0], -1, p1, {in_pipe[0], in_pipe[1], pcm_pipe[1]}) : -1;
            ::close(in_pipe[0]);
            ::close(pcm_pipe[0]);
            ::close(pcm_pipe[1]);
            if (p1 > 0 && p2 > 0) {
                sess->streaming_pipe_ = true;
                sess->write_fd_ = in_pipe[1];
                sess->pgid_ = p1;
                sess->pid1_ = p1;
                sess->pid2_ = p2;
                active_pgid_ = p1;
                active_pid1_ = p1;
                active_pid2_ = p2;
                active_write_fd_ = in_pipe[1];
                playing_.store(true);
                return sess;
            }
            ::close(in_pipe[1]);
            if (p1 > 0) { ::kill(-p1, SIGKILL); ::waitpid(p1, nullptr, 0); }
            if (p2 > 0) { ::kill(p2, SIGKILL); ::waitpid(p2, nullptr, 0); }
        } else {
            if (in_pipe[0] >= 0) { ::close(in_pipe[0]); ::close(in_pipe[1]); }
            if (pcm_pipe[0] >= 0) { ::close(pcm_pipe[0]); ::close(pcm_pipe[1]); }
        }
    }
#endif
    // Fallback (macOS or missing ffmpeg/sink): buffer chunks and play via play_bytes on finish()
    sess->streaming_pipe_ = false;
    return sess;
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
    if (!afplay.empty()) play_cmd = {afplay, in_path};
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
    if (wav_input && !paplay.empty()) play_cmd = {paplay, play_target};
    else if (wav_input && !pw_play.empty()) play_cmd = {pw_play, play_target};
    else if (wav_input && !aplay.empty()) play_cmd = {aplay, "-q", play_target};
    else if (!ffplay.empty()) play_cmd = {ffplay, "-nodisp", "-autoexit", "-loglevel", "error", in_path};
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
        kill_active_locked();
        pid = spawn_argv(play_cmd);
        if (pid < 0) {
            cleanup();
            out_error = "Failed to spawn audio player";
            return false;
        }
        active_pgid_ = pid;
        active_pid1_ = pid;
        active_pid2_ = -1;
        playing_.store(true);
    }

    int status = 0;
    bool ok = false;
    while (true) {
        if (stop_requested_.load()) {
            std::lock_guard<std::mutex> lk(mutex_);
            kill_active_locked();
            break;
        }
        pid_t r = ::waitpid(pid, &status, WNOHANG);
        if (r == pid) {
            ok = WIFEXITED(status) && (WEXITSTATUS(status) == 0);
            std::lock_guard<std::mutex> lk(mutex_);
            if (active_pid1_ == pid) { active_pid1_ = -1; active_pgid_ = -1; }
            break;
        }
        if (r < 0) {
            std::lock_guard<std::mutex> lk(mutex_);
            if (active_pid1_ == pid) { active_pid1_ = -1; active_pgid_ = -1; }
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

// ------------------------------------------------------------------ Streaming AudioRecorder

AudioRecorder::AudioRecorder() = default;

AudioRecorder::~AudioRecorder() {
    cancel();
}

void AudioRecorder::stop_child_locked() {
    if (active_pid_ > 0) {
        ::kill(-active_pid_, SIGTERM);
        reap_or_kill_pid(active_pid_, active_pid_, 250);
    }
    if (read_fd_ >= 0) {
        ::close(read_fd_);
        read_fd_ = -1;
    }
}

void AudioRecorder::reader_loop(int read_fd,
                                int channels,
                                ChunkCallback on_phrase_chunk,
                                VadEndCallback on_vad_end,
                                bool auto_endpoint) {
    constexpr uint32_t kRate = 16000;
    constexpr size_t kFrameSamples = 640;  // 40ms @ 16 kHz
    const size_t bytes_per_sample_frame = static_cast<size_t>(channels) * 2u;
    const size_t chunk_bytes = kFrameSamples * bytes_per_sample_frame;
    std::vector<uint8_t> raw(chunk_bytes);

    int best_ch = 0;
    double ch_ac_sum[2] = {0.0, 0.0};
    double ch_dc[2] = {0.0, 0.0};
    bool dc_init = false;
    int frame_idx = 0;

    double noise_floor = 0.00012;
    bool speech_seen = false;
    int speech_frames = 0;
    int silence_frames = 0;
    int seg_speech_frames = 0;
    bool vad_fired = false;

    std::vector<int16_t> seg_buf;
    seg_buf.reserve(kRate * 6u);

    auto read_exact = [&](uint8_t *dst, size_t n) -> size_t {
        size_t got = 0;
        while (got < n && !stop_reader_.load()) {
            struct pollfd pfd { read_fd, POLLIN, 0 };
            int pr = ::poll(&pfd, 1, 60);
            if (pr == 0) continue;
            if (pr < 0) {
                if (errno == EINTR) continue;
                break;
            }
            if (pfd.revents & (POLLIN | POLLHUP)) {
                ssize_t r = ::read(read_fd, dst + got, n - got);
                if (r > 0) got += static_cast<size_t>(r);
                else if (r == 0 || (errno != EINTR && errno != EAGAIN)) break;
            } else if (pfd.revents & (POLLERR | POLLNVAL)) {
                break;
            }
        }
        return got;
    };

    while (!stop_reader_.load()) {
        size_t got = read_exact(raw.data(), chunk_bytes);
        size_t frames = got / bytes_per_sample_frame;
        if (frames == 0) break;

        // Track per-channel DC & AC RMS on first few frames to pick best channel (ES8389 AMIC CH0)
        double frame_ac[2] = {0.0, 0.0};
        for (int ch = 0; ch < channels && ch < 2; ++ch) {
            double mean = 0.0;
            for (size_t i = 0; i < frames; ++i) {
                mean += static_cast<double>(static_cast<int16_t>(read_le16(raw.data() + i * bytes_per_sample_frame + ch * 2u)));
            }
            mean /= static_cast<double>(frames);
            if (!dc_init) ch_dc[ch] = mean;
            else ch_dc[ch] = ch_dc[ch] * 0.90 + mean * 0.10;

            double sum_sq = 0.0;
            for (size_t i = 0; i < frames; ++i) {
                double s = static_cast<double>(static_cast<int16_t>(read_le16(raw.data() + i * bytes_per_sample_frame + ch * 2u)));
                double v = (s - ch_dc[ch]) / 32768.0;
                sum_sq += v * v;
            }
            frame_ac[ch] = std::sqrt(sum_sq / static_cast<double>(frames));
        }
        dc_init = true;

        if (channels == 2 && frame_idx >= 2 && frame_idx < 10) {
            ch_ac_sum[0] += frame_ac[0];
            ch_ac_sum[1] += frame_ac[1];
            best_ch = (ch_ac_sum[1] > ch_ac_sum[0] * 1.15) ? 1 : 0;
        }

        double rms = frame_ac[best_ch];
        // Update smoothed UI level meter (0..1)
        float scaled = static_cast<float>(std::min(1.0, std::sqrt(rms * 24.0)));
        float prev_lv = live_level_.load();
        live_level_.store(prev_lv * 0.55f + scaled * 0.45f);

        // Append selected mono channel into segment buffer (cap at ~32s)
        if (seg_buf.size() + frames <= kRate * 32u) {
            for (size_t i = 0; i < frames; ++i) {
                int16_t s = static_cast<int16_t>(read_le16(raw.data() + i * bytes_per_sample_frame + best_ch * 2u));
                seg_buf.push_back(s);
            }
        }

        // Skip first 2 frames (~80ms) for VAD so ADC startup click doesn't trigger false speech
        if (frame_idx >= 2) {
            double speech_thresh = std::max(0.00018, noise_floor * 2.6);
            bool is_speech = (rms > speech_thresh);
            if (is_speech) {
                speech_seen = true;
                speech_frames++;
                seg_speech_frames++;
                silence_frames = 0;
            } else {
                silence_frames++;
                // Slowly adapt ambient noise floor during silence
                if (!speech_seen || silence_frames > 6) {
                    noise_floor = noise_floor * 0.94 + rms * 0.06;
                    if (noise_floor < 0.00004) noise_floor = 0.00004;
                    if (noise_floor > 0.04) noise_floor = 0.04;
                }
            }

            // Progressive mid-utterance phrase chunking while user keeps speaking:
            // Cut when >=1.28s speech + >=400ms pause, or >=3.6s continuous speech.
            bool pause_cut = (seg_speech_frames >= 32 && silence_frames >= 10);
            bool max_cut = (seg_buf.size() >= kRate * 36u / 10u && seg_speech_frames >= 25);
            if (on_phrase_chunk && !vad_fired && (pause_cut || max_cut) && seg_buf.size() >= kRate) {
                std::vector<uint8_t> chunk_wav;
                bool first_chunk = false;
                {
                    std::lock_guard<std::mutex> lk(mutex_);
                    first_chunk = skip_startup_pop_for_tail_;
                    skip_startup_pop_for_tail_ = false;
                    had_committed_chunks_ = true;
                }
                float crms = normalize_pcm_to_wav(seg_buf, kRate, chunk_wav, first_chunk);
                // Keep 120ms overlap tail so words straddling a cut aren't clipped
                size_t keep = std::min<size_t>(kRate / 8u, seg_buf.size());
                seg_buf.erase(seg_buf.begin(), seg_buf.end() - static_cast<std::ptrdiff_t>(keep));
                seg_speech_frames = 0;
                if (crms >= 0.000015f && chunk_wav.size() > 44u) {
                    on_phrase_chunk(std::move(chunk_wav));
                }
            }

            // Smart VAD auto-endpointing: >=320ms speech heard + >=1.04s silence
            if (auto_endpoint && on_vad_end && !vad_fired && speech_seen && speech_frames >= 8 && silence_frames >= 26) {
                vad_fired = true;
                on_vad_end();
                break;
            }
        }
        frame_idx++;
    }

    // Store remaining uncommitted tail safely for stop_tail_and_read()
    {
        std::lock_guard<std::mutex> lk(mutex_);
        tail_samples_.swap(seg_buf);
    }
    live_level_.store(0.0f);
}

bool AudioRecorder::start(const std::string &mic_source,
                          std::string &out_error,
                          ChunkCallback on_phrase_chunk,
                          VadEndCallback on_vad_end,
                          bool auto_endpoint) {
    out_error.clear();
    cancel();

    std::vector<std::string> cmd;
    int channels = 2;
    std::string ffmpeg = find_in_path("ffmpeg");
#ifdef __APPLE__
    (void)mic_source;
    channels = 1;
    if (!ffmpeg.empty()) {
        cmd = {ffmpeg, "-v", "error", "-f", "avfoundation", "-i", ":0",
               "-ar", "16000", "-ac", "1", "-f", "s16le", "pipe:1"};
    }
#else
    configure_es8389_mic(mic_source);
    const char *forced_alsa = std::getenv("M5_RAKAZO_MIC_ALSA_DEVICE");
    std::string arecord = find_in_path("arecord");
    std::string parecord = find_in_path("parecord");
    std::string pw_cat = find_in_path("pw-cat");
    // Preserve 2ch raw S16_LE 16 kHz capture for ES8389 AMIC/DMIC best-channel selection
    if (forced_alsa && forced_alsa[0] && !arecord.empty()) {
        cmd = {arecord, "-q", "-D", std::string(forced_alsa), "-f", "S16_LE",
               "-r", "16000", "-c", "2", "-t", "raw", "-"};
    } else if (!parecord.empty() && has_pulse_socket()) {
        cmd = {parecord, "--raw", "--format=s16le", "--rate=16000", "--channels=2", "--latency-msec=40"};
    } else if (!pw_cat.empty() && has_pulse_socket()) {
        cmd = {pw_cat, "--record", "--raw", "--format=s16", "--rate=16000", "--channels=2", "-"};
    } else if (!arecord.empty()) {
        std::string dev_str = "plughw:" + detect_es8389_card_index() + ",0";
        cmd = {arecord, "-q", "-D", dev_str, "-f", "S16_LE",
               "-r", "16000", "-c", "2", "-t", "raw", "-"};
    } else if (!ffmpeg.empty()) {
        cmd = {ffmpeg, "-v", "error", "-f", "pulse", "-i", "default",
               "-ar", "16000", "-ac", "2", "-f", "s16le", "pipe:1"};
    }
#endif

    if (cmd.empty()) {
        out_error = "No microphone recorder available";
        return false;
    }

    int out_pipe[2] = {-1, -1};
    if (::pipe(out_pipe) != 0) {
        out_error = "Failed to open microphone pipe";
        return false;
    }
    pid_t pid = spawn_argv_redirect(cmd, -1, out_pipe[1], 0, {out_pipe[0]});
    ::close(out_pipe[1]);
    if (pid < 0) {
        ::close(out_pipe[0]);
        out_error = "Failed to start microphone recorder";
        return false;
    }

    {
        std::lock_guard<std::mutex> lk(mutex_);
        active_pid_ = pid;
        read_fd_ = out_pipe[0];
        tail_samples_.clear();
        had_committed_chunks_ = false;
        skip_startup_pop_for_tail_ = true;
        stop_reader_.store(false);
        live_level_.store(0.0f);
        started_ms_.store(steady_now_ms());
        recording_.store(true);
        reader_thread_ = std::thread(&AudioRecorder::reader_loop, this, out_pipe[0], channels,
                                     std::move(on_phrase_chunk), std::move(on_vad_end), auto_endpoint);
    }
    return true;
}

bool AudioRecorder::stop_tail_and_read(std::vector<uint8_t> &out_wav,
                                       float &out_rms,
                                       bool &out_had_committed,
                                       std::string &out_error) {
    out_wav.clear();
    out_rms = 0.0f;
    out_had_committed = false;
    out_error.clear();

    std::thread joiner;
    {
        std::lock_guard<std::mutex> lk(mutex_);
        if (!recording_.load()) {
            out_error = "Not recording";
            return false;
        }
        stop_reader_.store(true);
        if (active_pid_ > 0) {
            ::kill(-active_pid_, SIGTERM);
        }
        joiner = std::move(reader_thread_);
    }

    if (joiner.joinable()) {
        if (joiner.get_id() == std::this_thread::get_id()) {
            joiner.detach();
        } else {
            joiner.join();
        }
    }

    std::vector<int16_t> samples;
    bool skip_pop = true;
    {
        std::lock_guard<std::mutex> lk(mutex_);
        stop_child_locked();
        recording_.store(false);
        started_ms_.store(0);
        live_level_.store(0.0f);
        samples.swap(tail_samples_);
        out_had_committed = had_committed_chunks_;
        skip_pop = skip_startup_pop_for_tail_;
    }

    if (samples.size() < 400u) {
        if (out_had_committed) return true;
        out_error = "Recording is empty";
        return false;
    }

    out_rms = normalize_pcm_to_wav(samples, 16000u, out_wav, skip_pop);
    if (out_wav.size() <= 44u && !out_had_committed) {
        out_error = "Recording is empty";
        return false;
    }
    return true;
}

bool AudioRecorder::stop_and_read(std::vector<uint8_t> &out_wav, float &out_rms, std::string &out_error) {
    bool dummy = false;
    return stop_tail_and_read(out_wav, out_rms, dummy, out_error);
}

void AudioRecorder::cancel() {
    std::thread joiner;
    {
        std::lock_guard<std::mutex> lk(mutex_);
        stop_reader_.store(true);
        if (active_pid_ > 0) {
            ::kill(-active_pid_, SIGTERM);
        }
        joiner = std::move(reader_thread_);
    }
    if (joiner.joinable()) {
        if (joiner.get_id() == std::this_thread::get_id()) {
            joiner.detach();
        } else {
            joiner.join();
        }
    }
    std::lock_guard<std::mutex> lk(mutex_);
    stop_child_locked();
    tail_samples_.clear();
    had_committed_chunks_ = false;
    recording_.store(false);
    started_ms_.store(0);
    live_level_.store(0.0f);
}

}  // namespace rakazo
