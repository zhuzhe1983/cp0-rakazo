# Kandao Focus 协议摘要（Rakazo 内置参考）

- **设备识别**：VID `0x3283` / PID `0x1110`，UVC 1.10，VideoControl 接口 0，Extension Unit ID `2`，GUID `2c49d16a-32b8-4485-3ea8-643a152362f2`（原始字节 `6ad1492cb83285443ea8643a152362f2`）。
- **EP0 控制请求**：`bmRequestType = 0x21`（写）/ `0xA1`（读），`bRequest = 0x01`（SET_CUR）/ `0x81`（GET_CUR），`wValue = selector << 8`，`wIndex = (2 << 8) | vc_iface`。
- **帧格式**：`uint32_le payload_len + uint8 op (1=写, 0=读选择) + uint8 subcmd + payload`。
- **云台方向（selector=3）**：上 `0`、下 `1`、左 `2`、右 `3`；启动子命令 `1`（payload：`dir, speed, time` 三个 uint32），停止子命令 `2`（payload：`dir` 一个 uint32）。
- **AI 跟踪（selector=1）**：子命令 `1` 写 1 字节开关（`0/1`），子命令 `5` 读 5 字节状态（首字节为开关）。
- **LAN ESP32 桥接**：WS-Discovery UDP `239.255.255.250:3702`；REST 接口 `/api/status`、`/api/ptz`、`/api/stop`、`/api/tracking`、`/api/camera/options`、`/api/camera/video`、`/api/camera/control`、`/api/camera/recover`（需头 `X-Focus-USB: 1`）、`/snapshot.jpg`、`/stream.mjpg`。
- **安全约束**：速度 `1–20`、时长 `1–1000 ms`；禁止假设 `TIME` 自动停机；无机械角度反馈；禁止执行固件刷写/恢复出厂命令。
