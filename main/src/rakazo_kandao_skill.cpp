#include "rakazo_kandao_skill.h"

#include "rakazo_http.h"

#include <arpa/inet.h>
#include <curl/curl.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/file.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>

#ifdef __linux__
#include <linux/usb/video.h>
#include <linux/usbdevice_fs.h>
#include <linux/uvcvideo.h>
#include <linux/videodev2.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#endif

#include <algorithm>
#include <array>
#include <cctype>
#include <cerrno>
#include <chrono>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <map>
#include <nlohmann/json.hpp>
#include <random>
#include <sstream>
#include <thread>

namespace rakazo {
namespace fs = std::filesystem;

namespace {

constexpr uint16_t kKfVid = 0x3283;
constexpr uint16_t kKfPid = 0x1110;
constexpr uint8_t kKfXuUnit = 2;
[[maybe_unused]] constexpr uint8_t kKfSetCur = 0x01;
[[maybe_unused]] constexpr uint8_t kKfGetCur = 0x81;
constexpr std::array<uint8_t, 16> kKfGuid = {
    0x6a, 0xd1, 0x49, 0x2c, 0xb8, 0x32, 0x85, 0x44,
    0x3e, 0xa8, 0x64, 0x3a, 0x15, 0x23, 0x62, 0xf2,
};

const char *kEmbeddedSkillMd = R"KF_SKILL(---
name: kandao-focus
description: 直接控制 Kandao Focus (3283:1110) USB 电动云台摄像头或 ESP32 Focus 网络桥接，无需安装 KandaoFocus 独立应用：查询状态、安全移动云台、四向急停、切换 AI 跟踪、拍摄快照、切换分辨率与画面参数、软件恢复 USB。
---

<!-- cardputerzero-rakazo-skill: kandao-focus v2 -->

# Kandao Focus 摄像头直接控制（Rakazo 内置独立能力）

本技能已内置于 CardputerZero 的 Rakazo 客户端中，**无需安装或启动 KandaoFocus 独立应用**，即可通过本机电脑桥接直接控制 Kandao Focus (`3283:1110`) 摄像头（同时支持 USB 直连与局域网 ESP32 Focus Bridge）。

## 可用命令入口

1. 原生命令（推荐，零 Python 依赖）：
   ```sh
   /usr/share/APPLaunch/bin/rakazo-kandao-focus <subcommand> ...
   # 或直接调用 Rakazo 二进制：
   /usr/share/APPLaunch/bin/M5CardputerZero-Rakazo --kandao-focus <subcommand> ...
   ```
2. 纯标准库 Python 备用脚本（已自动同步到当前 Bot 工作区）：
   ```sh
   python3 skills/kandao-focus/scripts/kandao_focus_ctl.py <subcommand> ...
   ```

## 常用命令

```sh
rakazo-kandao-focus detect
rakazo-kandao-focus discover
rakazo-kandao-focus status
rakazo-kandao-focus --mode net --host 192.168.4.1 status
rakazo-kandao-focus move right --speed 5 --duration-ms 150 --execute
rakazo-kandao-focus move left --speed 5 --duration-ms 150 --pause-tracking --execute
rakazo-kandao-focus stop
rakazo-kandao-focus tracking off --execute
rakazo-kandao-focus snapshot --output ./focus-snap.jpg
rakazo-kandao-focus --mode net --host <IP> options
rakazo-kandao-focus --mode net --host <IP> video 0 --execute
rakazo-kandao-focus --mode net --host <IP> control zoom 150 --execute
rakazo-kandao-focus --mode net --host <IP> recover-usb --execute
```

## 安全规则

1. 先读 `status`，再执行移动或参数修改；默认不加 `--execute` 只预览控制包，用户已授权动作加 `--execute`。
2. 速度限制 `1–20`，单步时长限制 `1–1000 ms`；`TIME` 字段不可当作硬件自动停止看门狗，必须依靠主机定时加显式 `STOP`。
3. AI 跟踪开启时普通移动拒绝执行；不要擅自永久关闭跟踪，需要临时微调时用 `--pause-tracking --execute`。
4. 无机械角度反馈，不得声称绝对角度或精确回中；禁止执行固件升级或恢复出厂命令。
)KF_SKILL";

const char *kEmbeddedFallbackPy = R"KF_PY(#!/usr/bin/env python3
"""Minimal fallback wrapper delegating to installed Rakazo Kandao Focus controller."""
import os, subprocess, sys
for cand in ("/usr/share/APPLaunch/bin/rakazo-kandao-focus", "/usr/share/APPLaunch/bin/M5CardputerZero-Rakazo"):
    if os.path.isfile(cand) and os.access(cand, os.X_OK):
        cmd = [cand, *sys.argv[1:]] if cand.endswith("rakazo-kandao-focus") else [cand, "--kandao-focus", *sys.argv[1:]]
        sys.exit(subprocess.call(cmd))
installed = "/usr/share/APPLaunch/share/rakazo/skills/kandao-focus/scripts/kandao_focus_ctl.py"
if os.path.isfile(installed) and os.path.realpath(installed) != os.path.realpath(__file__):
    sys.exit(subprocess.call([sys.executable, installed, *sys.argv[1:]]))
sys.stderr.write('{"ok":false,"error":"Rakazo Kandao Focus controller not installed"}\n')
sys.exit(1)
)KF_PY";

bool read_file_str(const fs::path &p, std::string &out) {
    std::ifstream ifs(p, std::ios::binary);
    if (!ifs.is_open()) return false;
    out.assign((std::istreambuf_iterator<char>(ifs)), std::istreambuf_iterator<char>());
    return !out.empty();
}

bool write_file_atomic(const fs::path &target, const std::string &content, mode_t mode) {
    std::error_code ec;
    if (target.has_parent_path()) fs::create_directories(target.parent_path(), ec);
    // Avoid needless rewrites if exact content already present
    std::string existing;
    if (read_file_str(target, existing) && existing == content) {
        ::chmod(target.c_str(), mode);
        return true;
    }
    fs::path tmp = target;
    tmp += ".tmp";
    {
        std::ofstream ofs(tmp, std::ios::binary | std::ios::trunc);
        if (!ofs.is_open()) return false;
        ofs.write(content.data(), static_cast<std::streamsize>(content.size()));
        if (!ofs.good()) return false;
    }
    ::chmod(tmp.c_str(), mode);
    fs::rename(tmp, target, ec);
    return !ec;
}

std::vector<fs::path> skill_dir_candidates(const std::string &exe_dir) {
    std::vector<fs::path> dirs;
    dirs.emplace_back("/usr/share/APPLaunch/share/rakazo/skills/kandao-focus");
    if (!exe_dir.empty()) {
        fs::path ed(exe_dir);
        dirs.push_back(ed / "../share/rakazo/skills/kandao-focus");
        dirs.push_back(ed / "../share/skills/kandao-focus");
        dirs.push_back(ed / "share/skills/kandao-focus");
    }
    dirs.emplace_back("share/skills/kandao-focus");
    return dirs;
}

inline void put_le32(uint8_t *p, uint32_t v) {
    p[0] = static_cast<uint8_t>(v & 0xFFu);
    p[1] = static_cast<uint8_t>((v >> 8) & 0xFFu);
    p[2] = static_cast<uint8_t>((v >> 16) & 0xFFu);
    p[3] = static_cast<uint8_t>((v >> 24) & 0xFFu);
}

[[maybe_unused]] inline uint32_t get_le32(const uint8_t *p) {
    return static_cast<uint32_t>(p[0]) | (static_cast<uint32_t>(p[1]) << 8) |
           (static_cast<uint32_t>(p[2]) << 16) | (static_cast<uint32_t>(p[3]) << 24);
}

inline uint16_t get_le16(const uint8_t *p) {
    return static_cast<uint16_t>(p[0]) | (static_cast<uint16_t>(p[1]) << 8);
}

std::string to_hex(const uint8_t *data, size_t len) {
    static const char kHex[] = "0123456789abcdef";
    std::string out(len * 2u, '0');
    for (size_t i = 0; i < len; ++i) {
        out[i * 2u] = kHex[(data[i] >> 4) & 0xFu];
        out[i * 2u + 1u] = kHex[data[i] & 0xFu];
    }
    return out;
}

std::vector<uint8_t> kf_frame(bool write, uint8_t cmd, const uint8_t *payload, size_t len) {
    std::vector<uint8_t> out(6 + len, 0);
    put_le32(out.data(), static_cast<uint32_t>(len));
    out[4] = write ? 1u : 0u;
    out[5] = cmd;
    if (len && payload) std::memcpy(out.data() + 6, payload, len);
    return out;
}

std::vector<uint8_t> kf_start(uint32_t dir, uint32_t speed, uint32_t dur_ms) {
    uint8_t p[12];
    put_le32(p, dir);
    put_le32(p + 4, speed);
    put_le32(p + 8, dur_ms);
    return kf_frame(true, 1, p, sizeof(p));
}

std::vector<uint8_t> kf_stop(uint32_t dir) {
    uint8_t p[4];
    put_le32(p, dir);
    return kf_frame(true, 2, p, sizeof(p));
}

bool kf_find_vc_cfg(const uint8_t *raw, size_t size, uint8_t &out_vc) {
    if (!raw || size < 9 || raw[0] != 9 || (raw[1] != 2 && raw[1] != 7)) return false;
    size_t total = get_le16(raw + 2);
    if (total != size) return false;
    bool video = false, found = false;
    uint8_t cur_if = 0, match_if = 0;
    for (size_t pos = 0; pos < size;) {
        const uint8_t *d = raw + pos;
        size_t len = d[0];
        if (len < 2 || pos + len > size) return false;
        if (d[1] == 4) {
            if (len < 9) return false;
            video = (d[5] == 14 && d[6] == 1 && d[3] == 0);
            cur_if = d[2];
        } else if (video && d[1] == 0x24) {
            if (len < 3) return false;
            if (d[2] == 6) {
                if (len < 23) return false;
                size_t pins = d[21];
                if (len < 24 + pins) return false;
                size_t csz = d[22 + pins];
                if (len != 24 + pins + csz) return false;
                if (d[3] == kKfXuUnit && std::memcmp(d + 4, kKfGuid.data(), 16) == 0 &&
                    csz > 0 && (d[23 + pins] & 4u)) {
                    if (found) return false;
                    found = true;
                    match_if = cur_if;
                }
            }
        }
        pos += len;
    }
    if (found) out_vc = match_if;
    return found;
}

[[maybe_unused]] bool kf_find_vc_sysfs(const uint8_t *raw, size_t size, uint8_t &out_vc) {
    if (!raw || size < 18 || raw[0] != 18 || raw[1] != 1) return false;
    if (get_le16(raw + 8) != kKfVid || get_le16(raw + 10) != kKfPid) return false;
    size_t pos = raw[0];
    while (pos + 9 <= size) {
        if (raw[pos] == 9 && (raw[pos + 1] == 2 || raw[pos + 1] == 7)) {
            size_t total = get_le16(raw + pos + 2);
            if (total >= 9 && pos + total <= size) {
                if (kf_find_vc_cfg(raw + pos, total, out_vc)) return true;
                pos += total;
                continue;
            }
        }
        break;
    }
    return false;
}

bool parse_dir_str(const std::string &s, uint32_t &out) {
    std::string l = s;
    for (char &c : l) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    if (l == "up") { out = 0; return true; }
    if (l == "down") { out = 1; return true; }
    if (l == "left") { out = 2; return true; }
    if (l == "right") { out = 3; return true; }
    return false;
}

const char *dir_str(uint32_t d) {
    static const char *kNames[] = {"up", "down", "left", "right"};
    return d < 4 ? kNames[d] : "unknown";
}

bool normalize_host(const std::string &raw, std::string &out_base, std::string &out_err) {
    std::string s = raw;
    while (!s.empty() && std::isspace(static_cast<unsigned char>(s.front()))) s.erase(s.begin());
    while (!s.empty() && std::isspace(static_cast<unsigned char>(s.back()))) s.pop_back();
    if (s.empty()) { out_err = "Host is empty"; return false; }
    if (s.find("://") == std::string::npos) s = "http://" + s;
    if (s.rfind("http://", 0) != 0) { out_err = "Only local http:// bridge host supported"; return false; }
    std::string rest = s.substr(7);
    while (!rest.empty() && rest.back() == '/') rest.pop_back();
    if (rest.empty() || rest.find_first_of("/?#@") != std::string::npos) {
        out_err = "Use host or host:port without credentials/path";
        return false;
    }
    out_base = "http://" + rest;
    return true;
}

struct UsbProbe {
    bool present = false;
    uint8_t vc = 0;
    std::string usbfs_path;
    std::string video_device;
    std::string error;
};

#ifdef __linux__
int xioctl(int fd, unsigned long req, void *arg) {
    int r;
    do { r = ::ioctl(fd, req, arg); } while (r == -1 && errno == EINTR);
    return r;
}

std::string read_trim(const fs::path &p) {
    std::ifstream ifs(p);
    std::string s;
    if (ifs.is_open()) std::getline(ifs, s);
    while (!s.empty() && (s.back() == '\n' || s.back() == '\r' || s.back() == ' ')) s.pop_back();
    return s;
}
#endif

UsbProbe probe_usb() {
    UsbProbe res;
#ifdef __linux__
    std::error_code ec;
    fs::path root("/sys/bus/usb/devices");
    if (!fs::is_directory(root, ec)) {
        res.error = "USB sysfs unavailable";
        return res;
    }
    std::vector<UsbProbe> found;
    for (const auto &ent : fs::directory_iterator(root, ec)) {
        if (read_trim(ent.path() / "idVendor") != "3283" ||
            read_trim(ent.path() / "idProduct") != "1110") continue;
        std::ifstream dfs(ent.path() / "descriptors", std::ios::binary);
        std::vector<uint8_t> raw((std::istreambuf_iterator<char>(dfs)), std::istreambuf_iterator<char>());
        uint8_t vc = 0;
        if (!kf_find_vc_sysfs(raw.data(), raw.size(), vc)) continue;
        int bus = std::atoi(read_trim(ent.path() / "busnum").c_str());
        int dev = std::atoi(read_trim(ent.path() / "devnum").c_str());
        char pbuf[64];
        std::snprintf(pbuf, sizeof(pbuf), "/dev/bus/usb/%03d/%03d", bus, dev);

        UsbProbe item;
        item.present = true;
        item.vc = vc;
        item.usbfs_path = pbuf;
        std::string canon = fs::weakly_canonical(ent.path(), ec).string();
        fs::path v4l("/sys/class/video4linux");
        if (fs::is_directory(v4l, ec)) {
            std::vector<std::string> vdevs;
            for (const auto &ve : fs::directory_iterator(v4l, ec)) {
                std::string nm = ve.path().filename().string();
                if (nm.rfind("video", 0) != 0) continue;
                std::string vc_path = fs::weakly_canonical(ve.path() / "device", ec).string();
                if (!ec && vc_path.rfind(canon, 0) == 0) vdevs.push_back("/dev/" + nm);
            }
            std::sort(vdevs.begin(), vdevs.end());
            for (const auto &vd : vdevs) {
                int vfd = ::open(vd.c_str(), O_RDWR | O_NONBLOCK);
                if (vfd < 0) vfd = ::open(vd.c_str(), O_RDONLY | O_NONBLOCK);
                if (vfd < 0) continue;
                struct v4l2_capability cap{};
                bool ok = (xioctl(vfd, VIDIOC_QUERYCAP, &cap) == 0);
                uint32_t caps = (cap.capabilities & V4L2_CAP_DEVICE_CAPS) ? cap.device_caps : cap.capabilities;
                ::close(vfd);
                if (ok && (caps & V4L2_CAP_VIDEO_CAPTURE)) { item.video_device = vd; break; }
            }
        }
        found.push_back(std::move(item));
    }
    if (found.empty()) res.error = "No Kandao Focus (3283:1110) USB camera detected";
    else if (found.size() > 1) res.error = "Multiple 3283:1110 devices detected";
    else return found[0];
#else
    res.error = "Direct Linux USB requires Linux (use --mode net --host <IP> on macOS)";
#endif
    return res;
}

#ifdef __linux__
class LinuxUsbSession {
public:
    bool open(const UsbProbe &dev, std::string &err) {
        vc_ = dev.vc;
        fd_ = ::open(dev.usbfs_path.c_str(), O_RDWR);
        if (fd_ >= 0) {
            struct usbdevfs_getdriver gd{};
            gd.interface = vc_;
            if (xioctl(fd_, USBDEVFS_GETDRIVER, &gd) == 0 && gd.driver[0]) {
                struct usbdevfs_ioctl cmd{static_cast<int>(vc_), USBDEVFS_DISCONNECT, nullptr};
                if (xioctl(fd_, USBDEVFS_IOCTL, &cmd) == 0) detached_ = true;
            }
            unsigned int iface = vc_;
            if (xioctl(fd_, USBDEVFS_CLAIMINTERFACE, &iface) == 0) {
                claimed_ = true;
                return true;
            }
            err = "claim failed: " + std::string(std::strerror(errno));
            close();
        } else {
            err = "open " + dev.usbfs_path + ": " + std::string(std::strerror(errno));
        }
        if (!dev.video_device.empty()) {
            vfd_ = ::open(dev.video_device.c_str(), O_RDWR | O_NONBLOCK);
            if (vfd_ >= 0) {
                use_uvc_ = true;
                err.clear();
                return true;
            }
        }
        return false;
    }

    bool transfer(uint8_t sel, uint8_t req, const uint8_t *tx, size_t tx_len,
                  std::vector<uint8_t> *rx, size_t rx_len, std::string &err) {
        bool is_read = (req & 0x80u) != 0;
        size_t len = is_read ? rx_len : tx_len;
        if (use_uvc_) {
            uint16_t ctrl_len = 60;
            uint8_t lb[2] = {0, 0};
            struct uvc_xu_control_query lq{kKfXuUnit, sel, UVC_GET_LEN, 2, lb};
            if (xioctl(vfd_, UVCIOC_CTRL_QUERY, &lq) == 0) {
                uint16_t rep = static_cast<uint16_t>(lb[0]) | (static_cast<uint16_t>(lb[1]) << 8);
                if (rep >= 6 && rep <= 256) ctrl_len = rep;
            }
            if (len > ctrl_len) { err = "XU size exceeds control length"; return false; }
            std::vector<uint8_t> buf(ctrl_len, 0);
            if (!is_read && tx && len) std::memcpy(buf.data(), tx, len);
            struct uvc_xu_control_query q{kKfXuUnit, sel, req, ctrl_len, buf.data()};
            if (xioctl(vfd_, UVCIOC_CTRL_QUERY, &q) != 0) {
                err = "UVCIOC_CTRL_QUERY failed: " + std::string(std::strerror(errno));
                return false;
            }
            if (is_read && rx) rx->assign(buf.begin(), buf.begin() + static_cast<std::ptrdiff_t>(len));
            return true;
        }
        std::vector<uint8_t> buf(len, 0);
        if (!is_read && tx && len) std::memcpy(buf.data(), tx, len);
        struct usbdevfs_ctrltransfer ct{};
        ct.bRequestType = is_read ? 0xA1u : 0x21u;
        ct.bRequest = req;
        ct.wValue = static_cast<uint16_t>(sel) << 8;
        ct.wIndex = static_cast<uint16_t>((static_cast<uint16_t>(kKfXuUnit) << 8) | vc_);
        ct.wLength = static_cast<uint16_t>(len);
        ct.timeout = 1000;
        ct.data = buf.data();
        int r = xioctl(fd_, USBDEVFS_CONTROL, &ct);
        if (r != static_cast<int>(len)) {
            err = r < 0 ? ("USBDEVFS_CONTROL: " + std::string(std::strerror(errno))) : "short USB transfer";
            return false;
        }
        if (is_read && rx) *rx = std::move(buf);
        return true;
    }

    bool read_xu(uint8_t sel, uint8_t cmd, size_t cap, std::vector<uint8_t> &out, std::string &err) {
        auto sf = kf_frame(false, cmd, nullptr, 0);
        if (!transfer(sel, kKfSetCur, sf.data(), sf.size(), nullptr, 0, err)) return false;
        std::vector<uint8_t> raw;
        if (!transfer(sel, kKfGetCur, nullptr, 0, &raw, cap + 4, err)) return false;
        if (raw.size() < 4) { err = "short XU response"; return false; }
        uint32_t act = get_le32(raw.data());
        if (act > cap || act > raw.size() - 4) { err = "invalid XU length"; return false; }
        out.assign(raw.begin() + 4, raw.begin() + 4 + act);
        return true;
    }

    void close() {
        if (vfd_ >= 0) { ::close(vfd_); vfd_ = -1; }
        if (fd_ >= 0) {
            if (claimed_) { unsigned int i = vc_; xioctl(fd_, USBDEVFS_RELEASEINTERFACE, &i); claimed_ = false; }
            if (detached_) { struct usbdevfs_ioctl cmd{static_cast<int>(vc_), USBDEVFS_CONNECT, nullptr}; xioctl(fd_, USBDEVFS_IOCTL, &cmd); detached_ = false; }
            ::close(fd_);
            fd_ = -1;
        }
    }
    ~LinuxUsbSession() { close(); }

private:
    int fd_ = -1, vfd_ = -1;
    uint8_t vc_ = 0;
    bool claimed_ = false, detached_ = false, use_uvc_ = false;
};

bool capture_v4l2_jpeg(const std::string &vdev, std::vector<uint8_t> &out_jpg, std::string &err) {
    if (vdev.empty()) { err = "No V4L2 device found"; return false; }
    int fd = ::open(vdev.c_str(), O_RDWR | O_NONBLOCK);
    if (fd < 0) { err = "Cannot open " + vdev; return false; }
    struct v4l2_format fmt{};
    fmt.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    fmt.fmt.pix.width = 1280;
    fmt.fmt.pix.height = 720;
    fmt.fmt.pix.pixelformat = V4L2_PIX_FMT_MJPEG;
    if (xioctl(fd, VIDIOC_S_FMT, &fmt) != 0 || fmt.fmt.pix.pixelformat != V4L2_PIX_FMT_MJPEG) {
        ::close(fd);
        err = "MJPEG unsupported on " + vdev;
        return false;
    }
    struct v4l2_requestbuffers req{};
    req.count = 4;
    req.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    req.memory = V4L2_MEMORY_MMAP;
    if (xioctl(fd, VIDIOC_REQBUFS, &req) != 0 || req.count == 0) { ::close(fd); err = "REQBUFS failed"; return false; }
    struct MB { void *p = nullptr; size_t l = 0; };
    std::vector<MB> bufs(req.count);
    bool ok = true;
    for (unsigned i = 0; i < req.count; ++i) {
        struct v4l2_buffer b{};
        b.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
        b.memory = V4L2_MEMORY_MMAP;
        b.index = i;
        if (xioctl(fd, VIDIOC_QUERYBUF, &b) != 0) { ok = false; break; }
        bufs[i].l = b.length;
        bufs[i].p = ::mmap(nullptr, b.length, PROT_READ | PROT_WRITE, MAP_SHARED, fd, b.m.offset);
        if (bufs[i].p == MAP_FAILED) { bufs[i].p = nullptr; ok = false; break; }
        if (xioctl(fd, VIDIOC_QBUF, &b) != 0) { ok = false; break; }
    }
    enum v4l2_buf_type t = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    if (ok && xioctl(fd, VIDIOC_STREAMON, &t) != 0) ok = false;
    bool got = false;
    if (ok) {
        auto dl = std::chrono::steady_clock::now() + std::chrono::seconds(4);
        int frames = 0;
        while (std::chrono::steady_clock::now() < dl && frames < 6) {
            struct pollfd pfd{fd, POLLIN, 0};
            if (::poll(&pfd, 1, 500) <= 0) continue;
            struct v4l2_buffer b{};
            b.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
            b.memory = V4L2_MEMORY_MMAP;
            if (xioctl(fd, VIDIOC_DQBUF, &b) != 0) break;
            const auto *bytes = static_cast<const uint8_t *>(bufs[b.index].p);
            if (b.bytesused >= 4 && bytes[0] == 0xFF && bytes[1] == 0xD8 && ++frames >= 5) {
                out_jpg.assign(bytes, bytes + b.bytesused);
                got = true;
            }
            xioctl(fd, VIDIOC_QBUF, &b);
            if (got) break;
        }
        xioctl(fd, VIDIOC_STREAMOFF, &t);
    }
    for (auto &mb : bufs) if (mb.p) ::munmap(mb.p, mb.l);
    ::close(fd);
    if (!got) err = "Failed to capture MJPEG frame";
    return got;
}
#endif

std::string xml_tag(const std::string &xml, const std::string &lname) {
    size_t pos = 0;
    while (pos < xml.size()) {
        size_t o = xml.find('<', pos);
        if (o == std::string::npos) break;
        size_t c = xml.find('>', o + 1);
        if (c == std::string::npos) break;
        std::string tag = xml.substr(o + 1, c - o - 1);
        if (!tag.empty() && tag[0] != '/' && tag[0] != '?' && tag[0] != '!') {
            size_t sp = tag.find_first_of(" \t\r\n/");
            std::string full = (sp == std::string::npos) ? tag : tag.substr(0, sp);
            size_t col = full.rfind(':');
            std::string loc = (col == std::string::npos) ? full : full.substr(col + 1);
            if (loc == lname) {
                size_t e = xml.find("</" + full + ">", c + 1);
                if (e != std::string::npos) return xml.substr(c + 1, e - (c + 1));
            }
        }
        pos = c + 1;
    }
    return {};
}

nlohmann::json discover_bridges_json(int timeout_ms = 1600) {
    nlohmann::json arr = nlohmann::json::array();
    int sock = ::socket(AF_INET, SOCK_DGRAM, 0);
    if (sock < 0) return arr;
    unsigned char ttl = 1;
    ::setsockopt(sock, IPPROTO_IP, IP_MULTICAST_TTL, &ttl, sizeof(ttl));
    std::random_device rd;
    char uuid_buf[40];
    std::snprintf(uuid_buf, sizeof(uuid_buf), "%08x-%04x-4%03x-8%03x-%08x%04x",
                  rd(), rd() & 0xFFFFu, rd() & 0xFFFu, rd() & 0xFFFu, rd(), rd() & 0xFFFFu);
    std::string msg_id = std::string("urn:uuid:") + uuid_buf;
    std::string probe =
        "<s:Envelope xmlns:s=\"http://www.w3.org/2003/05/soap-envelope\" "
        "xmlns:a=\"http://schemas.xmlsoap.org/ws/2004/08/addressing\" "
        "xmlns:d=\"http://schemas.xmlsoap.org/ws/2005/04/discovery\" "
        "xmlns:dn=\"http://www.onvif.org/ver10/network/wsdl\">"
        "<s:Header><a:MessageID>" + msg_id + "</a:MessageID>"
        "<a:To>urn:schemas-xmlsoap-org:ws:2005:04/discovery</a:To>"
        "<a:Action>http://schemas.xmlsoap.org/ws/2005/04/discovery/Probe</a:Action></s:Header>"
        "<s:Body><d:Probe><d:Types>dn:NetworkVideoTransmitter</d:Types></d:Probe></s:Body></s:Envelope>";
    struct sockaddr_in mcast{};
    mcast.sin_family = AF_INET;
    mcast.sin_port = htons(3702);
    ::inet_pton(AF_INET, "239.255.255.250", &mcast.sin_addr);
    ::sendto(sock, probe.data(), probe.size(), 0, reinterpret_cast<struct sockaddr *>(&mcast), sizeof(mcast));

    std::map<std::string, nlohmann::json> seen;
    auto dl = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
    char buf[16384];
    while (std::chrono::steady_clock::now() < dl) {
        auto rem = std::chrono::duration_cast<std::chrono::milliseconds>(dl - std::chrono::steady_clock::now()).count();
        if (rem <= 0) break;
        struct pollfd pfd{sock, POLLIN, 0};
        if (::poll(&pfd, 1, static_cast<int>(std::min<long long>(rem, 150))) <= 0) continue;
        struct sockaddr_in peer{};
        socklen_t plen = sizeof(peer);
        ssize_t n = ::recvfrom(sock, buf, sizeof(buf) - 1, 0, reinterpret_cast<struct sockaddr *>(&peer), &plen);
        if (n <= 0) continue;
        std::string xml(buf, static_cast<size_t>(n));
        if (xml_tag(xml, "RelatesTo") != msg_id) continue;
        std::string types = xml_tag(xml, "Types");
        bool is_nvt = (types.find("NetworkVideoTransmitter") != std::string::npos);
        char ip[INET_ADDRSTRLEN] = {0};
        ::inet_ntop(AF_INET, &peer.sin_addr, ip, sizeof(ip));
        std::istringstream iss(xml_tag(xml, "XAddrs"));
        std::string addr;
        while (iss >> addr) {
            if (!is_nvt && addr.find("/onvif/") == std::string::npos) continue;
            size_t sep = addr.find("://");
            std::string h = ip;
            if (sep != std::string::npos) {
                std::string r = addr.substr(sep + 3);
                size_t sl = r.find('/');
                h = (sl == std::string::npos) ? r : r.substr(0, sl);
            }
            if (!seen.count(h)) {
                seen[h] = {{"host", h}, {"address", addr}, {"source", std::string(ip)}};
            }
        }
    }
    ::close(sock);
    for (auto &kv : seen) arr.push_back(kv.second);
    return arr;
}

HttpResponse bridge_call(const std::string &base, const std::string &method, const std::string &path,
                         const std::string &json_body = {}, const std::vector<std::string> &extra_hdrs = {},
                         long timeout_ms = 5000) {
    std::vector<std::string> hdrs = extra_hdrs;
    if (!json_body.empty()) hdrs.push_back("Content-Type: application/json");
    return HttpClient::request(method, base + path, hdrs, json_body, 2500, timeout_ms, nullptr, 4u * 1024u * 1024u);
}

}  // namespace

std::string load_kandao_skill_markdown(const std::string &exe_dir) {
    for (const auto &d : skill_dir_candidates(exe_dir)) {
        std::string text;
        if (read_file_str(d / "SKILL.md", text)) return text;
    }
    return std::string(kEmbeddedSkillMd);
}

std::string load_kandao_skill_script(const std::string &exe_dir) {
    for (const auto &d : skill_dir_candidates(exe_dir)) {
        std::string text;
        if (read_file_str(d / "scripts/kandao_focus_ctl.py", text)) return text;
    }
    return std::string(kEmbeddedFallbackPy);
}

bool provision_local_kandao_skill(const std::string &workspace_dir, const std::string &exe_dir) {
    if (workspace_dir.empty()) return false;
    fs::path base = fs::path(workspace_dir) / "skills" / "kandao-focus";
    bool ok1 = write_file_atomic(base / "SKILL.md", load_kandao_skill_markdown(exe_dir), 0644);
    bool ok2 = write_file_atomic(base / "scripts" / "kandao_focus_ctl.py", load_kandao_skill_script(exe_dir), 0755);
    return ok1 && ok2;
}

std::string ensure_shared_kandao_skill(const std::string &exe_dir) {
    const char *home = std::getenv("HOME");
    std::string h = (home && home[0]) ? std::string(home) : "/tmp";
    std::string root = h + "/.local/share/cardputerzero-rakazo";
    provision_local_kandao_skill(root, exe_dir);
    if (::access("/usr/share/APPLaunch/bin/rakazo-kandao-focus", X_OK) == 0) {
        return "/usr/share/APPLaunch/bin/rakazo-kandao-focus";
    }
    return root + "/skills/kandao-focus/scripts/kandao_focus_ctl.py";
}

int run_kandao_focus_cli(const std::vector<std::string> &args) {
    HttpClient::global_init();
    auto done = [](int code) {
        HttpClient::global_cleanup();
        return code;
    };
    auto fail = [&](const std::string &msg) {
        nlohmann::json j = {{"ok", false}, {"error", msg}};
        std::fprintf(stderr, "%s\n", j.dump().c_str());
        return done(1);
    };

    std::string mode = "auto";
    std::string host;
    if (const char *eh = std::getenv("FOCUS_BRIDGE_HOST"); eh && eh[0]) host = eh;
    int speed = 5;
    int duration_ms = 150;
    bool execute = false;
    bool pause_tracking = false;
    std::string out_path;
    std::vector<std::string> pos;

    for (size_t i = 0; i < args.size(); ++i) {
        const std::string &a = args[i];
        if (a == "--mode" && i + 1 < args.size()) mode = args[++i];
        else if (a == "--host" && i + 1 < args.size()) host = args[++i];
        else if (a == "--speed" && i + 1 < args.size()) speed = std::atoi(args[++i].c_str());
        else if (a == "--duration-ms" && i + 1 < args.size()) duration_ms = std::atoi(args[++i].c_str());
        else if ((a == "--output" || a == "-o") && i + 1 < args.size()) out_path = args[++i];
        else if (a == "--execute") execute = true;
        else if (a == "--pause-tracking") pause_tracking = true;
        else pos.push_back(a);
    }

    if (pos.empty()) {
        return fail("Usage: --kandao-focus [--mode auto|usb|net] [--host IP] <detect|discover|status|move|stop|tracking|snapshot|options|video|control|recover-usb>");
    }

    const std::string &cmd = pos[0];
    if (cmd == "discover") {
        std::printf("%s\n", discover_bridges_json(1600).dump(2).c_str());
        return done(0);
    }
    if (cmd == "detect") {
        UsbProbe u = probe_usb();
        nlohmann::json j = {
            {"usb", {{"present", u.present}, {"usbfs_path", u.usbfs_path}, {"video_device", u.video_device},
                     {"vc_interface", u.vc}, {"error", u.error}}},
            {"bridges", discover_bridges_json(1400)},
        };
        std::printf("%s\n", j.dump(2).c_str());
        return done(0);
    }

    bool mut = (cmd == "move" || cmd == "tracking" || cmd == "video" || cmd == "control" || cmd == "recover-usb");
    if (mut && !execute) {
        nlohmann::json plan = {{"dry_run", true}, {"command", cmd}, {"mode", mode}, {"host", host}};
        if (cmd == "move" && pos.size() >= 2) {
            uint32_t dir = 0;
            if (!parse_dir_str(pos[1], dir)) return fail("Invalid direction");
            if (speed < 1 || speed > 20 || duration_ms < 1 || duration_ms > 1000) {
                return fail("speed must be 1..20, duration_ms 1..1000");
            }
            auto sp = kf_start(dir, static_cast<uint32_t>(speed), static_cast<uint32_t>(duration_ms));
            auto stp = kf_stop(dir);
            plan["direction"] = dir_str(dir);
            plan["speed"] = speed;
            plan["duration_ms"] = duration_ms;
            plan["pause_tracking"] = pause_tracking;
            plan["start_packet_hex"] = to_hex(sp.data(), sp.size());
            plan["stop_packet_hex"] = to_hex(stp.data(), stp.size());
        }
        std::printf("%s\n", plan.dump(2).c_str());
        return done(0);
    }

    bool use_usb = false;
    if (mode == "usb") {
        use_usb = true;
    } else if (mode == "net") {
        if (host.empty()) {
            auto found = discover_bridges_json(1500);
            if (!found.empty()) host = found[0].value("host", "");
            else return fail("--host required (no ESP32 Focus Bridge discovered)");
        }
    } else {
        UsbProbe u = probe_usb();
        if (u.present) use_usb = true;
        else if (!host.empty()) use_usb = false;
        else {
            auto found = discover_bridges_json(1500);
            if (!found.empty()) host = found[0].value("host", "");
            else return fail("No Kandao Focus USB camera (3283:1110) or LAN bridge found");
        }
    }

    if (use_usb) {
#ifdef __linux__
        UsbProbe dev = probe_usb();
        if (!dev.present) return fail(dev.error);
        if (cmd == "snapshot") {
            if (out_path.empty()) return fail("snapshot requires --output <file.jpg>");
            std::vector<uint8_t> jpg;
            std::string err;
            if (!capture_v4l2_jpeg(dev.video_device, jpg, err)) return fail(err);
            std::ofstream ofs(out_path, std::ios::binary | std::ios::trunc);
            ofs.write(reinterpret_cast<const char *>(jpg.data()), static_cast<std::streamsize>(jpg.size()));
            if (!ofs.good()) return fail("Failed to write snapshot");
            nlohmann::json j = {{"ok", true}, {"transport", "usb"}, {"saved", out_path}, {"bytes", jpg.size()}};
            std::printf("%s\n", j.dump(2).c_str());
            return done(0);
        }
        // Advisory lock matching focus.py
        const char *home = std::getenv("HOME");
        std::string ldir = (home && home[0]) ? (std::string(home) + "/.cache/kandao-focus") : "/tmp/kandao-focus";
        std::error_code ec;
        fs::create_directories(ldir, ec);
        int lfd = ::open((ldir + "/control.lock").c_str(), O_CREAT | O_RDWR, 0600);
        if (lfd >= 0) ::flock(lfd, LOCK_EX);

        LinuxUsbSession sess;
        std::string err;
        if (!sess.open(dev, err)) {
            if (lfd >= 0) { ::flock(lfd, LOCK_UN); ::close(lfd); }
            return fail(err);
        }
        int rc = 0;
        if (cmd == "status") {
            nlohmann::json out = {{"ok", true}, {"transport", "usb"}, {"position_feedback", false}, {"fields", nlohmann::json::object()}};
            std::vector<uint8_t> buf;
            if (sess.read_xu(6, 1, 8, buf, err)) {
                while (!buf.empty() && buf.back() == 0) buf.pop_back();
                out["firmware"] = std::string(buf.begin(), buf.end());
            }
            if (sess.read_xu(1, 5, 5, buf, err) && buf.size() == 5) {
                out["tracking"] = (buf[0] != 0);
                out["fields"]["tracking_hex"] = to_hex(buf.data(), buf.size());
            }
            std::printf("%s\n", out.dump(2).c_str());
        } else if (cmd == "stop") {
            std::vector<uint32_t> dirs;
            if (pos.size() >= 2) {
                uint32_t d = 0;
                if (!parse_dir_str(pos[1], d)) rc = 1;
                else dirs.push_back(d);
            } else {
                dirs = {0, 1, 2, 3};
            }
            for (uint32_t d : dirs) {
                auto sp = kf_stop(d);
                std::string serr;
                sess.transfer(3, kKfSetCur, sp.data(), sp.size(), nullptr, 0, serr);
            }
            nlohmann::json out = {{"ok", rc == 0}, {"transport", "usb"}, {"stop_sent", true}};
            std::printf("%s\n", out.dump(2).c_str());
        } else if (cmd == "tracking" && pos.size() >= 2) {
            bool en = (pos[1] == "on");
            uint8_t v = en ? 1 : 0;
            auto f = kf_frame(true, 1, &v, 1);
            if (!sess.transfer(1, kKfSetCur, f.data(), f.size(), nullptr, 0, err)) rc = 1;
            std::vector<uint8_t> rb;
            if (rc == 0 && (!sess.read_xu(1, 5, 5, rb, err) || rb.empty() || (rb[0] != 0) != en)) {
                err = "Tracking readback mismatch";
                rc = 1;
            }
            if (rc == 0) {
                nlohmann::json out = {{"ok", true}, {"transport", "usb"}, {"tracking", en}};
                std::printf("%s\n", out.dump(2).c_str());
            }
        } else if (cmd == "move" && pos.size() >= 2) {
            uint32_t dir = 0;
            if (!parse_dir_str(pos[1], dir) || speed < 1 || speed > 20 || duration_ms < 1 || duration_ms > 1000) {
                err = "Invalid move arguments";
                rc = 1;
            } else {
                std::vector<uint8_t> ai;
                if (!sess.read_xu(1, 5, 5, ai, err) || ai.size() != 5) {
                    rc = 1;
                } else if (ai[0] && !pause_tracking) {
                    err = "AI tracking is ON; pass --pause-tracking";
                    rc = 1;
                } else {
                    bool paused = false;
                    if (ai[0]) {
                        paused = true;
                        uint8_t off = 0;
                        auto tf = kf_frame(true, 1, &off, 1);
                        sess.transfer(1, kKfSetCur, tf.data(), tf.size(), nullptr, 0, err);
                    }
                    auto sp = kf_start(dir, static_cast<uint32_t>(speed), static_cast<uint32_t>(duration_ms));
                    if (sess.transfer(3, kKfSetCur, sp.data(), sp.size(), nullptr, 0, err)) {
                        std::this_thread::sleep_for(std::chrono::milliseconds(duration_ms));
                    } else {
                        rc = 1;
                    }
                    auto stp = kf_stop(dir);
                    std::string serr;
                    sess.transfer(3, kKfSetCur, stp.data(), stp.size(), nullptr, 0, serr);
                    if (paused) {
                        uint8_t on = 1;
                        auto tf = kf_frame(true, 1, &on, 1);
                        std::string rerr;
                        sess.transfer(1, kKfSetCur, tf.data(), tf.size(), nullptr, 0, rerr);
                    }
                    if (rc == 0) {
                        nlohmann::json out = {{"ok", true}, {"transport", "usb"}, {"direction", dir_str(dir)},
                                              {"speed", speed}, {"duration_ms", duration_ms}, {"stop_sent", true}};
                        std::printf("%s\n", out.dump(2).c_str());
                    }
                }
            }
        } else {
            err = "Unsupported USB command: " + cmd;
            rc = 1;
        }
        sess.close();
        if (lfd >= 0) { ::flock(lfd, LOCK_UN); ::close(lfd); }
        return rc == 0 ? done(0) : fail(err);
#else
        return fail("USB direct control requires Linux");
#endif
    }

    // LAN ESP32 Focus Bridge path
    std::string base, err;
    if (!normalize_host(host, base, err)) return fail(err);

    if (cmd == "status") {
        auto r = bridge_call(base, "GET", "/api/status");
        if (!r.error.empty() || r.status_code != 200) return fail(r.error.empty() ? ("HTTP " + std::to_string(r.status_code)) : r.error);
        std::printf("%s\n", r.body.c_str());
        return done(0);
    }
    if (cmd == "options") {
        auto r = bridge_call(base, "GET", "/api/camera/options");
        if (!r.error.empty() || r.status_code != 200) return fail(r.error.empty() ? ("HTTP " + std::to_string(r.status_code)) : r.error);
        std::printf("%s\n", r.body.c_str());
        return done(0);
    }
    if (cmd == "stop") {
        auto r = bridge_call(base, "POST", "/api/stop");
        if (!r.error.empty() || r.status_code != 200) return fail(r.error.empty() ? ("HTTP " + std::to_string(r.status_code)) : r.error);
        std::printf("%s\n", r.body.c_str());
        return done(0);
    }
    if (cmd == "tracking" && pos.size() >= 2) {
        nlohmann::json b = {{"enabled", pos[1] == "on"}};
        auto r = bridge_call(base, "POST", "/api/tracking", b.dump());
        if (!r.error.empty() || r.status_code != 200) return fail(r.error.empty() ? ("HTTP " + std::to_string(r.status_code)) : r.error);
        std::printf("%s\n", r.body.c_str());
        return done(0);
    }
    if (cmd == "move" && pos.size() >= 2) {
        uint32_t dir = 0;
        if (!parse_dir_str(pos[1], dir) || speed < 1 || speed > 20 || duration_ms < 1 || duration_ms > 1000) {
            return fail("Invalid direction/speed/duration");
        }
        bool paused = false;
        if (pause_tracking) {
            auto st = bridge_call(base, "GET", "/api/status");
            try {
                auto j = nlohmann::json::parse(st.body);
                if (j.contains("camera") && j["camera"].value("tracking", false)) {
                    auto tr = bridge_call(base, "POST", "/api/tracking", nlohmann::json({{"enabled", false}}).dump());
                    if (tr.status_code == 200) {
                        paused = true;
                        std::this_thread::sleep_for(std::chrono::milliseconds(100));
                    }
                }
            } catch (...) {}
        }
        double vel = static_cast<double>(speed) / 20.0;
        double pan = (dir == 2) ? -vel : (dir == 3 ? vel : 0.0);
        double tilt = (dir == 0) ? vel : (dir == 1 ? -vel : 0.0);
        auto r = bridge_call(base, "POST", "/api/ptz",
                             nlohmann::json({{"pan", pan}, {"tilt", tilt}, {"duration_ms", duration_ms}}).dump());
        if (r.error.empty() && r.status_code == 200) {
            std::this_thread::sleep_for(std::chrono::milliseconds(duration_ms));
        }
        bridge_call(base, "POST", "/api/stop");
        if (paused) {
            bridge_call(base, "POST", "/api/tracking", nlohmann::json({{"enabled", true}}).dump());
        }
        if (!r.error.empty() || r.status_code != 200) return fail(r.error.empty() ? r.body : r.error);
        nlohmann::json out = {{"ok", true}, {"transport", "net"}, {"host", base}, {"direction", dir_str(dir)},
                              {"speed", speed}, {"duration_ms", duration_ms}, {"stop_sent", true}};
        std::printf("%s\n", out.dump(2).c_str());
        return done(0);
    }
    if (cmd == "snapshot") {
        if (out_path.empty()) return fail("snapshot requires --output <file.jpg>");
        auto r = bridge_call(base, "GET", "/snapshot.jpg", {}, {}, 6000);
        if (!r.error.empty() || r.status_code != 200 || r.body.size() < 4 ||
            static_cast<uint8_t>(r.body[0]) != 0xFF || static_cast<uint8_t>(r.body[1]) != 0xD8) {
            return fail(r.error.empty() ? "Invalid JPEG snapshot" : r.error);
        }
        std::ofstream ofs(out_path, std::ios::binary | std::ios::trunc);
        ofs.write(r.body.data(), static_cast<std::streamsize>(r.body.size()));
        if (!ofs.good()) return fail("Failed to write snapshot");
        nlohmann::json out = {{"ok", true}, {"transport", "net"}, {"saved", out_path}, {"bytes", r.body.size()}};
        std::printf("%s\n", out.dump(2).c_str());
        return done(0);
    }
    if (cmd == "video" && pos.size() >= 2) {
        auto opts = bridge_call(base, "GET", "/api/camera/options");
        if (opts.status_code != 200) return fail("Cannot read camera options");
        auto oj = nlohmann::json::parse(opts.body);
        auto r = bridge_call(base, "POST", "/api/camera/video",
                             nlohmann::json({{"epoch", oj.value("epoch", 0)}, {"mode", std::atoi(pos[1].c_str())}}).dump());
        if (!r.error.empty() || r.status_code != 200) return fail(r.error.empty() ? r.body : r.error);
        std::printf("%s\n", r.body.c_str());
        return done(0);
    }
    if (cmd == "control" && pos.size() >= 3) {
        auto opts = bridge_call(base, "GET", "/api/camera/options");
        if (opts.status_code != 200) return fail("Cannot read camera options");
        auto oj = nlohmann::json::parse(opts.body);
        auto r = bridge_call(base, "POST", "/api/camera/control",
                             nlohmann::json({{"epoch", oj.value("epoch", 0)}, {"id", pos[1]}, {"value", std::atoll(pos[2].c_str())}}).dump());
        if (!r.error.empty() || r.status_code != 200) return fail(r.error.empty() ? r.body : r.error);
        std::printf("%s\n", r.body.c_str());
        return done(0);
    }
    if (cmd == "recover-usb") {
        auto r = bridge_call(base, "POST", "/api/camera/recover", {}, {"X-Focus-USB: 1"}, 16000);
        if (!r.error.empty() || r.status_code != 200) return fail(r.error.empty() ? r.body : r.error);
        std::printf("%s\n", r.body.c_str());
        return done(0);
    }
    return fail("Unsupported command: " + cmd);
}

}  // namespace rakazo
