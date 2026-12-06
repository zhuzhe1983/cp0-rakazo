<div align="center">
  <img src="share/images/rakazo.png" width="96" height="96" alt="Rakazo Icon" />
  <h1>Rakazo for CardputerZero</h1>
  <p><strong>Native 320 × 170 LVGL 9.5 client for self-hosted and cloud <a href="https://github.com/elie222/rakazo">Rakazo</a> AI teammates on CardputerZero</strong></p>
  <p>SSE Streaming Chat · Bidirectional Voice (STT/TTS) · Inline Images · Auto PC Bridge · Standalone Kandao Focus Camera Skill</p>
  <p>
    <a href="https://cardputer.cc">CardputerZero Store (Code: <code>RKZO</code>)</a> ·
    <a href="https://github.com/zhuzhe1983/cp0-KandaoFocus">KandaoFocus App</a> ·
    <a href="https://github.com/zhuzhe1983/esp32-KandaoFocus">ESP32 Focus Bridge</a>
  </p>
</div>

---

## Screenshots

<table>
  <tr>
    <td align="center" width="50%">
      <img src="store/screenshots/rakazo-roster-320x170.png" width="340" alt="Roster &amp; Spaces" /><br />
      <b>Spaces, Agents &amp; Group Chats Roster</b>
    </td>
    <td align="center" width="50%">
      <img src="store/screenshots/rakazo-chat-320x170.png" width="340" alt="SSE Streaming Chat &amp; Inline Image" /><br />
      <b>Live SSE Chat, Tool Activity &amp; Inline Images</b>
    </td>
  </tr>
  <tr>
    <td align="center" width="50%">
      <img src="store/screenshots/rakazo-approval-320x170.png" width="340" alt="Human-in-the-Loop Approval Card" /><br />
      <b>Human-in-the-Loop Approvals &amp; Choices</b>
    </td>
    <td align="center" width="50%">
      <img src="store/screenshots/rakazo-settings-v04-320x170.png" width="340" alt="Settings, PC Bridge &amp; Focus Skill Synced v2" /><br />
      <b>PC Bridge &amp; Built-in Kandao Focus Skill (Synced v2)</b>
    </td>
  </tr>
  <tr>
    <td align="center" colspan="2">
      <img src="store/screenshots/rakazo-login-320x170.png" width="340" alt="Sign In (Password / 6-Digit Email Code)" /><br />
      <b>Self-Hosted / Cloud Sign In (Password &amp; 6-Digit Email OTP)</b>
    </td>
  </tr>
</table>

## Features

- **Native Rakazo API & Auth**
  - Connects to self-hosted LAN/Tailscale (`http://`) or public HTTPS (`https://`) Rakazo instances.
  - Verifies servers via `POST /rpc/health` and discovers auth options via `GET /api/auth/capabilities`.
  - Supports **Email + Password** (`/api/auth/sign-in/email`) and **6-digit Email Code (OTP)** (`/api/auth/email-otp/send-verification-otp`, `/api/auth/sign-in/email-otp`).
  - Uses signed Bearer authentication (`Origin: rakazo://`, `Authorization: Bearer <token>`, `x-rakazo-space-id`) and persists configuration with `0600` permissions under `~/.config/cardputerzero-rakazo/config.json`.
- **Organizations, Spaces, Bots & Group Chats**
  - Browse workspaces via `/rpc/organizations/list` and `/rpc/spaces/list`.
  - Switch spaces in Roster or switch agents/groups directly inside Chat with `Left` / `Right` (`Z` / `C`).
  - Highlights pinned chats, unread blue indicators, active runs, and pending approval badges.
- **Live SSE Streaming Chat, Tool Activity & Inline Images**
  - Real-time thread stream (`/rpc/threads/subscribe`) and account notifications (`/rpc/notifications/subscribe`) over `libcurl` in background threads.
  - Default-on settings (all toggleable in Settings): **Stream Replies**, **Tool Activity**, **Load Web Images**, and **Auto Allow PC** (automatic WebSocket PC Bridge pairing).
  - Supports older history pagination (`/rpc/threads/messages`), sending messages (`/rpc/threads/send`), mid-run follow-ups (`/rpc/threads/followUp`), stopping runs (`/rpc/threads/stop`), retrying failed runs (`/rpc/threads/retry`), and automatic mark-read (`/rpc/threads/markRead`).
  - Renders compact Markdown, tool step summaries, attachments, and inline artifact/web PNG & JPEG images for 320 × 170 readability.
- **Built-in Standalone Kandao Focus Camera Skill & Controller**
  - Works completely standalone **without** the `KandaoFocus` app installed.
  - Bundles `share/skills/kandao-focus/` (`SKILL.md`, zero-dependency stdlib `scripts/kandao_focus_ctl.py`, `references/protocol.md`), udev rules (`99-rakazo-kandao-focus.rules`), and a native C++ headless controller (`M5CardputerZero-Rakazo --kandao-focus ...` / `rakazo-kandao-focus`).
  - Automatically syncs/upgrades the `kandao-focus` skill on the connected Rakazo workspace via `/rpc/agentSkills/*` and provisions `skills/kandao-focus/` into local PC Bridge bot workspaces (toggleable in Settings -> `Focus Skill`).
  - Supports both **USB direct** (`3283:1110` via Linux `USBDEVFS_CONTROL` + `UVCIOC_CTRL_QUERY` fallback + V4L2 snapshot) and **LAN ESP32 Focus Bridge** ([zhuzhe1983/esp32-KandaoFocus](https://github.com/zhuzhe1983/esp32-KandaoFocus), WS-Discovery + HTTP REST/snapshot), enforcing host-timed STOP and AI-tracking pause/restore safety invariants.
- **Bidirectional Voice (STT & TTS)**
  - On-device microphone recording over ES8389 `AMIC` with automatic gain control (AGC) and server STT (`/rpc/audio/transcribe`).
  - On-demand and auto TTS reply playback (`/rpc/audio/synthesize`) through CardputerZero speaker output.
- **Human-in-the-Loop Approvals & Choices**
  - Lists waiting runs across the space (`/rpc/runs/list`) and renders inline approval, choice, and MCP tool-question cards.
  - Submit `Allow` / `Always` / `Deny`, multiple-choice answers (`/rpc/threads/answer`), or tool elicitation responses (`/rpc/threads/answerToolQuestion`).
- **Bot Routines**
  - Inspect routines (`/rpc/routines/list`), toggle active/paused (`/rpc/routines/update`), and trigger immediate test runs (`/rpc/routines/testRun`).
- **Multilingual UI & CardputerZero Ergonomics**
  - English, Simplified Chinese (`zh-CN`), and Japanese (`ja`) with system locale auto-detection and runtime font switching (`DejaVu Sans`, `JetBrains Mono`, `AlibabaPuHuiTi` / `Noto Sans CJK SC/JP`).
  - Refreshed-image framebuffer detection (`LV_LINUX_FBDEV_DEVICE`, `/dev/fb_lcd`, `fb_st7789v`, `panel-mipi-dbid`, 320×170 geometry).
  - Runtime TCA8418 keymap loader (`/usr/share/keymaps/tca8418_keypad_m5stack_keymap.map`).

## Controls

### Navigation Screens (Roster, Chat, Approvals, Spaces, Routines, Settings)
- **`F` / `X`** or **`Up` / `Down`**: Move selection or scroll messages in Chat (`PageUp` / `PageDown` fast-scrolls).
- **`Z` / `C`** or **`Left` / `Right`**: Switch agents/groups in Chat, or switch Spaces in Roster.
- **`Space` / `V`** (in Chat): Start/stop voice input (STT); **`P`**: Read latest bot reply aloud (TTS).
- **`4` / `5` / `6` / `7` / `8`**: Bottom quick-action bar aligned over the physical number keys:
  - Roster: `4` Space · `5` Sync · `6` Approve · `7` Settings · `8` Routines (bots)
  - Chat: `4` Back · `5` Voice · `6` Reply / Answer · `7` Stop / Retry / Older / Sync · `8` Speak / Mute / Routines
- **`Enter` / `OK`**: Open selected chat, reply/answer, or confirm selection.
- **Short `Esc`**: Return one screen / close modal.
- **Long `Esc` (~0.9 s)**: Exit application cleanly.

### Text-Entry Screens (Sign In, Compose)
- Printable letters (`f/z/x/c`), digits (`4/5/6/7/8`), and `Sym` symbols are never intercepted.
- **`Up` / `Down` / `Tab`**: Switch form fields.
- **`Backspace` / `Delete`**: Delete characters.
- **`Enter`**: Advance field or send message (`Shift+Enter` inserts newline in Compose).
- **Short `Esc`**: Cancel back to previous screen.

## Build & Test

```bash
# Run protocol, keymap, config, Kandao skill sync, and live HTTP/SSE integration tests
c++ -std=c++17 -I main/include -I /opt/homebrew/include \
  tests/rakazo_protocol_test.cpp main/src/rakazo_protocol.cpp \
  main/src/rakazo_config.cpp main/src/rakazo_http.cpp \
  main/src/rakazo_client.cpp main/src/rakazo_audio.cpp \
  main/src/rakazo_device_bridge.cpp main/src/rakazo_kandao_skill.cpp \
  main/src/keyboard_keymap.c \
  -lcurl -lpthread -o /tmp/rakazo_protocol_test
python3 tests/mock_rakazo_server.py 18765 &
/tmp/rakazo_protocol_test http://127.0.0.1:18765

# Standalone Kandao Focus camera CLI (works without KandaoFocus app installed)
./dist/M5CardputerZero-Rakazo --kandao-focus status
./dist/M5CardputerZero-Rakazo --kandao-focus move right --speed 5 --duration-ms 120 --execute
./dist/M5CardputerZero-Rakazo --kandao-focus snapshot --output /tmp/kandao.jpg

# Local macOS SDL debug build
scons -j8

# CardputerZero ARM64 fbdev cross-build
CONFIG_REPO_AUTOMATION=1 CardputerZero=y scons -j8

# Package ARM64 Debian .deb
./scripts/build_deb.sh

# Deploy to CardputerZero over SSH
./deploy_cardputerzero.sh cardputerzero.local pi
```

## License

MIT — see [LICENSE](LICENSE).
