---
name: kandao-focus
description: 直接控制 Kandao Focus (3283:1110) USB 电动云台摄像头或 ESP32 Focus 网络桥接，无需安装 KandaoFocus 独立应用：查询状态、安全移动云台、四向急停、切换 AI 跟踪、拍摄快照、切换分辨率与画面参数、软件恢复 USB。
---

<!-- cardputerzero-rakazo-skill: kandao-focus v2 -->

# Kandao Focus 摄像头直接控制（Rakazo 内置独立能力）

本技能已内置于 CardputerZero 的 Rakazo 客户端中，**无需安装或启动 KandaoFocus 独立应用**，即可通过本机电脑桥接直接控制 Kandao Focus (`3283:1110`) 摄像头（同时支持 USB 直连与局域网 ESP32 Focus Bridge）。

## 可用命令入口（按优先级选择）

在 CardputerZero 本机电脑上执行命令时，优先使用 Rakazo 自带的原生命令，其次使用工作区内自带的纯标准库 Python 脚本（零第三方依赖）：

1. 原生命令（推荐，零 Python 依赖）：
   ```sh
   /usr/share/APPLaunch/bin/rakazo-kandao-focus <subcommand> ...
   # 或直接调用 Rakazo 二进制：
   /usr/share/APPLaunch/bin/M5CardputerZero-Rakazo --kandao-focus <subcommand> ...
   ```
2. 纯标准库 Python 备用脚本（已自动同步到当前 Bot 工作区与系统目录）：
   ```sh
   python3 skills/kandao-focus/scripts/kandao_focus_ctl.py <subcommand> ...
   # 或：
   python3 /usr/share/APPLaunch/share/rakazo/skills/kandao-focus/scripts/kandao_focus_ctl.py <subcommand> ...
   ```

## 常用操作

默认 `--mode auto` 会优先检测本机 USB 直连的 `3283:1110` 摄像头；若未插入 USB，则使用 `--host` / 环境变量 `FOCUS_BRIDGE_HOST`，或自动通过 WS-Discovery (`239.255.255.250:3702`) 发现局域网内的 ESP32 Focus 网络桥。

```sh
# 1. 检测本地 USB 相机与局域网 Focus 桥接
rakazo-kandao-focus detect
rakazo-kandao-focus discover

# 2. 先读取摄像头真实状态（固件、AI 跟踪、编码/分辨率、连接方式）
rakazo-kandao-focus status
rakazo-kandao-focus --mode net --host 192.168.4.1 status

# 3. 安全移动云台（默认仅打印预演包；用户已授权的实际移动加 --execute）
rakazo-kandao-focus move right --speed 5 --duration-ms 150 --execute
rakazo-kandao-focus move up --speed 5 --duration-ms 120 --execute

# 若 AI 跟踪已打开且用户要求手动微调后恢复跟踪，加 --pause-tracking：
rakazo-kandao-focus move left --speed 5 --duration-ms 150 --pause-tracking --execute

# 4. 紧急停止（单方向或全四向 STOP，直接执行）
rakazo-kandao-focus stop
rakazo-kandao-focus stop right

# 5. 开关 AI 跟踪（持续生效，仅在用户明确要求时切换）
rakazo-kandao-focus tracking off --execute
rakazo-kandao-focus tracking on --execute

# 6. 拍摄 JPEG 快照（USB 模式走 V4L2，网络桥走 /snapshot.jpg）
rakazo-kandao-focus snapshot --output ./focus-snap.jpg

# 7. 网络桥专用：查看/切换分辨率与画面参数、软件恢复 USB
rakazo-kandao-focus --mode net --host <IP> options
rakazo-kandao-focus --mode net --host <IP> video 0 --execute
rakazo-kandao-focus --mode net --host <IP> control zoom 150 --execute
rakazo-kandao-focus --mode net --host <IP> recover-usb --execute
```

## 安全与协议规则（必须遵守）

1. **先读后动**：执行移动、切换模式或参数前，先运行 `status` 确认连接与 AI 跟踪状态。
2. **有界运动与显式 STOP**：速度原始值限制 `1–20`（建议先用 `5`），单步时长限制 `1–1000 ms`（建议 `100–200 ms`）。相机协议中的 `TIME` 字段不是已验证的硬件自动停止看门狗，必须依靠主机计时后发送独立 `STOP`；异常或取消时立即发送全四向 `stop`。
3. **AI 跟踪保护**：AI 跟踪开启时，普通 `move` 会拒绝执行；不要擅自永久关闭用户的 AI 跟踪。需临时手动移动时使用 `--pause-tracking --execute` 自动关闭并恢复。
4. **诚实汇报**：
   - 仅当命令返回 `"ok": true` 时确认控制指令已送达；USB/HTTP 传输成功不等于机械角度回读。
   - Kandao Focus 没有可用的机械编码器角度反馈，**禁止**声称绝对角度、精确回中或 90° 软限位；反向移动只能称为近似回移。
   - 若用户要求“看看画面”，请先 `snapshot --output ...` 保存真实照片并结合图像查看或回传给用户。
5. **禁止危险命令**：禁止通过 USB XU 执行固件升级、恢复出厂设置、未知 SET 子命令或未验证的校准命令。
6. **权限排查**：USB 直连在 Linux 上优先使用 `/dev/bus/usb`（随 Rakazo 安装 `99-rakazo-kandao-focus.rules` 免 root 访问），在无 usbfs 写权限时自动回退到 `/dev/video*` 的 `UVCIOC_CTRL_QUERY`。如提示权限不足，提醒用户重新插拔摄像头或检查用户是否属于 `video` 组。
