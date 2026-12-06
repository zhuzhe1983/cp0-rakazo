#include "rakazo_config.h"

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <sstream>

#include <nlohmann/json.hpp>

namespace rakazo {
namespace {

bool ensure_parent_dir(const std::string &file_path) {
    size_t slash = file_path.rfind('/');
    if (slash == std::string::npos || slash == 0) return true;
    std::string dir = file_path.substr(0, slash);
    std::string cur;
    size_t pos = 0;
    if (dir[0] == '/') {
        cur = "/";
        pos = 1;
    }
    while (pos <= dir.size()) {
        size_t next = dir.find('/', pos);
        std::string part = (next == std::string::npos) ? dir.substr(pos) : dir.substr(pos, next - pos);
        if (!part.empty()) {
            if (!cur.empty() && cur.back() != '/') cur.push_back('/');
            cur += part;
            if (mkdir(cur.c_str(), 0700) != 0 && errno != EEXIST) {
                return false;
            }
        }
        if (next == std::string::npos) break;
        pos = next + 1;
    }
    chmod(dir.c_str(), 0700);
    return true;
}

}  // namespace

std::string default_config_path() {
    const char *override_path = std::getenv("M5_RAKAZO_CONFIG_PATH");
    if (override_path && override_path[0]) return std::string(override_path);

    const char *xdg = std::getenv("XDG_CONFIG_HOME");
    if (xdg && xdg[0]) {
        return std::string(xdg) + "/cardputerzero-rakazo/config.json";
    }
    const char *home = std::getenv("HOME");
    if (home && home[0]) {
        return std::string(home) + "/.config/cardputerzero-rakazo/config.json";
    }
    return "/tmp/cardputerzero-rakazo-config.json";
}

std::string default_computer_root() {
    const char *override_path = std::getenv("M5_RAKAZO_COMPUTER_ROOT");
    if (override_path && override_path[0]) return std::string(override_path);

    const char *xdg = std::getenv("XDG_DATA_HOME");
    if (xdg && xdg[0]) {
        return std::string(xdg) + "/cardputerzero-rakazo";
    }
    const char *home = std::getenv("HOME");
    if (home && home[0]) {
        return std::string(home) + "/.local/share/cardputerzero-rakazo";
    }
    return "/tmp/cardputerzero-rakazo-data";
}

bool load_client_config(const std::string &path, ClientConfig &out_cfg) {
    std::ifstream ifs(path);
    if (!ifs.is_open()) return false;
    std::ostringstream oss;
    oss << ifs.rdbuf();
    try {
        auto j = nlohmann::json::parse(oss.str());
        if (!j.is_object()) return false;
        if (j.contains("server_url") && j["server_url"].is_string()) out_cfg.server_url = j["server_url"].get<std::string>();
        if (j.contains("email") && j["email"].is_string()) out_cfg.email = j["email"].get<std::string>();
        if (j.contains("bearer_token") && j["bearer_token"].is_string()) out_cfg.bearer_token = j["bearer_token"].get<std::string>();
        if (j.contains("space_id") && j["space_id"].is_string()) out_cfg.space_id = j["space_id"].get<std::string>();
        if (j.contains("chat_id") && j["chat_id"].is_string()) out_cfg.chat_id = j["chat_id"].get<std::string>();
        if (j.contains("chat_is_group") && j["chat_is_group"].is_boolean()) out_cfg.chat_is_group = j["chat_is_group"].get<bool>();
        if (j.contains("language") && j["language"].is_string()) out_cfg.language = j["language"].get<std::string>();
        if (j.contains("auto_mark_read") && j["auto_mark_read"].is_boolean()) out_cfg.auto_mark_read = j["auto_mark_read"].get<bool>();
        if (j.contains("auto_speak") && j["auto_speak"].is_boolean()) out_cfg.auto_speak = j["auto_speak"].get<bool>();
        if (j.contains("voice_vad_auto_stop") && j["voice_vad_auto_stop"].is_boolean()) out_cfg.voice_vad_auto_stop = j["voice_vad_auto_stop"].get<bool>();
        if (j.contains("voice_continuous") && j["voice_continuous"].is_boolean()) out_cfg.voice_continuous = j["voice_continuous"].get<bool>();
        if (j.contains("mic_source") && j["mic_source"].is_string()) out_cfg.mic_source = j["mic_source"].get<std::string>();
        if (j.contains("stream_replies") && j["stream_replies"].is_boolean()) out_cfg.stream_replies = j["stream_replies"].get<bool>();
        if (j.contains("show_tool_activity") && j["show_tool_activity"].is_boolean()) out_cfg.show_tool_activity = j["show_tool_activity"].get<bool>();
        if (j.contains("load_remote_images") && j["load_remote_images"].is_boolean()) out_cfg.load_remote_images = j["load_remote_images"].get<bool>();
        if (j.contains("auto_allow_computer") && j["auto_allow_computer"].is_boolean()) out_cfg.auto_allow_computer = j["auto_allow_computer"].get<bool>();
        if (j.contains("sync_camera_skill") && j["sync_camera_skill"].is_boolean()) out_cfg.sync_camera_skill = j["sync_camera_skill"].get<bool>();
        if (j.contains("device_id") && j["device_id"].is_string()) out_cfg.device_id = j["device_id"].get<std::string>();
        if (j.contains("device_token") && j["device_token"].is_string()) out_cfg.device_token = j["device_token"].get<std::string>();
        if (j.contains("device_user_id") && j["device_user_id"].is_string()) out_cfg.device_user_id = j["device_user_id"].get<std::string>();
        if (j.contains("device_server_url") && j["device_server_url"].is_string()) out_cfg.device_server_url = j["device_server_url"].get<std::string>();
        if (j.contains("device_name") && j["device_name"].is_string()) out_cfg.device_name = j["device_name"].get<std::string>();
        return true;
    } catch (...) {
        return false;
    }
}

bool save_client_config(const std::string &path, const ClientConfig &cfg, std::string &out_error) {
    out_error.clear();
    if (!ensure_parent_dir(path)) {
        out_error = "Failed to create config directory";
        return false;
    }

    nlohmann::json j = {
        {"server_url", cfg.server_url},
        {"email", cfg.email},
        {"bearer_token", cfg.bearer_token},
        {"space_id", cfg.space_id},
        {"chat_id", cfg.chat_id},
        {"chat_is_group", cfg.chat_is_group},
        {"language", cfg.language},
        {"auto_mark_read", cfg.auto_mark_read},
        {"auto_speak", cfg.auto_speak},
        {"voice_vad_auto_stop", cfg.voice_vad_auto_stop},
        {"voice_continuous", cfg.voice_continuous},
        {"mic_source", cfg.mic_source},
        {"stream_replies", cfg.stream_replies},
        {"show_tool_activity", cfg.show_tool_activity},
        {"load_remote_images", cfg.load_remote_images},
        {"auto_allow_computer", cfg.auto_allow_computer},
        {"sync_camera_skill", cfg.sync_camera_skill},
        {"device_id", cfg.device_id},
        {"device_token", cfg.device_token},
        {"device_user_id", cfg.device_user_id},
        {"device_server_url", cfg.device_server_url},
        {"device_name", cfg.device_name},
    };
    std::string payload = j.dump(2) + "\n";

    std::string tmp_path = path + ".tmp";
    int fd = open(tmp_path.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0600);
    if (fd < 0) {
        out_error = std::string("Cannot write config: ") + std::strerror(errno);
        return false;
    }
    fchmod(fd, 0600);

    size_t written = 0;
    while (written < payload.size()) {
        ssize_t n = write(fd, payload.data() + written, payload.size() - written);
        if (n <= 0) {
            int err = errno;
            close(fd);
            unlink(tmp_path.c_str());
            out_error = std::string("Write error: ") + std::strerror(err);
            return false;
        }
        written += static_cast<size_t>(n);
    }
    fsync(fd);
    close(fd);

    if (rename(tmp_path.c_str(), path.c_str()) != 0) {
        out_error = std::string("Rename failed: ") + std::strerror(errno);
        unlink(tmp_path.c_str());
        return false;
    }
    chmod(path.c_str(), 0600);
    return true;
}

}  // namespace rakazo
