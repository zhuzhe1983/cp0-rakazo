#!/usr/bin/env python3
"""Local HTTP/1.1 + SSE mock server implementing Rakazo's exact /api/auth/* and /rpc/* wire protocol."""

import base64
import hashlib
import json
import struct
import sys
import threading
import time
import zlib
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer

SIGNED_TOKEN = "rkz_demo_token.signature123"
DEVICE_TOKEN = "rkz_cp0_device_token_999"


def _make_sample_png(width=64, height=32):
    def chunk(tag, data):
        return struct.pack("!I", len(data)) + tag + data + struct.pack("!I", zlib.crc32(tag + data) & 0xFFFFFFFF)

    rows = bytearray()
    for y in range(height):
        rows.append(0)
        for x in range(width):
            if (x + y) % 12 < 6:
                rows.extend((255, 120, 28))
            else:
                rows.extend((28, 195, 176))
    ihdr = struct.pack("!IIBBBBB", width, height, 8, 2, 0, 0, 0)
    return b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", ihdr) + chunk(b"IDAT", zlib.compress(bytes(rows))) + chunk(b"IEND", b"")


SAMPLE_PNG = _make_sample_png()


def _ws_send_text(sock, text):
    payload = text.encode("utf-8")
    n = len(payload)
    hdr = bytearray([0x81])
    if n < 126:
        hdr.append(n)
    elif n < 65536:
        hdr.append(126)
        hdr.extend(struct.pack("!H", n))
    else:
        hdr.append(127)
        hdr.extend(struct.pack("!Q", n))
    sock.sendall(bytes(hdr) + payload)


def _ws_recv_frame(sock):
    def read_n(k):
        buf = bytearray()
        while len(buf) < k:
            chunk = sock.recv(k - len(buf))
            if not chunk:
                raise EOFError()
            buf.extend(chunk)
        return bytes(buf)

    b1, b2 = read_n(2)
    op = b1 & 0x0F
    masked = bool(b2 & 0x80)
    length = b2 & 0x7F
    if length == 126:
        length = struct.unpack("!H", read_n(2))[0]
    elif length == 127:
        length = struct.unpack("!Q", read_n(8))[0]
    mask = read_n(4) if masked else b""
    pay = read_n(length) if length else b""
    if masked:
        pay = bytes(b ^ mask[i & 3] for i, b in enumerate(pay))
    return op, pay


class MockState:
    def __init__(self):
        self.lock = threading.Lock()
        self.seq = 12
        self.approval_answered = False
        self.approval_answer = ""
        self.unread_ops = True
        self.routine_active = True
        self.stream_replies = False
        self.agent_skills = [
            {
                "id": "skill_kandao_legacy",
                "name": "kandao-focus",
                "description": "Legacy v1 Kandao Focus skill",
                "content": "---\nname: kandao-focus\ndescription: Legacy\n---\n<!-- cardputerzero-rakazo-skill: kandao-focus v1 -->\nOld body",
                "source": "user",
                "readOnly": False,
                "files": {},
                "createdAt": "2026-11-28T00:00:00Z",
                "updatedAt": "2026-11-28T00:00:00Z",
            }
        ]
        self.paired_devices = []
        self.revoked_devices = 0
        self.ws_sock = None
        self.ws_lock = threading.Lock()
        self.ws_ready = threading.Event()
        self.voice_prepare_calls = 0
        self.voice_speak_calls = []
        self.last_run_completed_at = 0.0
        self.messages = [
            {
                "id": "msg_1",
                "threadId": "th_ops",
                "seq": 10,
                "role": "user",
                "blocks": [{"kind": "text", "text": "Check nightly cluster health and prepare release v1.4."}],
            },
            {
                "id": "msg_2",
                "threadId": "th_ops",
                "seq": 11,
                "role": "bot",
                "runId": "run_ops_1",
                "blocks": [
                    {"kind": "steps", "steps": [{"label": "Check pods", "count": 3}, {"label": "Fetch chart", "count": 1}], "durationMs": 1200},
                    {
                        "kind": "text",
                        "text": "Cluster healthy: 12/12 pods green, p95 latency 42ms. Release **v1.4.0** is ready.",
                    },
                    {"kind": "image", "artifactId": "art_1", "name": "chart.png", "mimeType": "image/png"},
                ],
            },
            {
                "id": "msg_3",
                "threadId": "th_ops",
                "seq": 12,
                "role": "bot",
                "runId": "run_ops_1",
                "blocks": [
                    {
                        "kind": "ask",
                        "title": "Deploy v1.4.0 to prod",
                        "question": "Allow OpsBot to run `kubectl rollout` on prod-eu?",
                        "summary": "Target: api-gateway (3 replicas)",
                        "approvalEffectId": "eff_deploy_140",
                        "status": "pending",
                        "actions": [
                            {"id": "allow", "label": "Allow"},
                            {"id": "always", "label": "Always"},
                            {"id": "deny", "label": "Deny"},
                        ],
                    }
                ],
            },
        ]
        self.sse_queues = []

    def push_thread_event(self, ev):
        with self.lock:
            for q in list(self.sse_queues):
                q.append(ev)


STATE = MockState()


class Handler(BaseHTTPRequestHandler):
    protocol_version = "HTTP/1.1"

    def log_message(self, fmt, *args):
        pass

    def _read_json(self):
        length = int(self.headers.get("Content-Length", "0") or "0")
        raw = self.rfile.read(length) if length > 0 else b""
        if not raw:
            return {}
        return json.loads(raw.decode("utf-8"))

    def _send_json(self, code, payload, extra_headers=None):
        data = json.dumps(payload).encode("utf-8")
        self.send_response(code)
        self.send_header("Content-Type", "application/json")
        self.send_header("Content-Length", str(len(data)))
        if extra_headers:
            for k, v in extra_headers.items():
                self.send_header(k, v)
        self.end_headers()
        self.wfile.write(data)

    def _require_auth(self):
        if self.headers.get("Origin") != "rakazo://":
            self._send_json(403, {"json": {"code": "FORBIDDEN", "message": "Missing Origin: rakazo://"}})
            return False
        if self.headers.get("Authorization") != f"Bearer {SIGNED_TOKEN}":
            self._send_json(401, {"json": {"code": "UNAUTHORIZED", "message": "Invalid bearer token"}})
            return False
        return True

    def do_DELETE(self):
        if self.path == "/api/devices/self":
            if self.headers.get("Authorization") != f"Bearer {DEVICE_TOKEN}":
                self._send_json(401, {"error": "Unauthorized"})
                return
            with STATE.lock:
                STATE.revoked_devices += 1
            STATE.ws_ready.clear()
            self._send_json(204, {})
            return
        self._send_json(404, {"message": "Not found"})

    def do_GET(self):
        if self.path == "/health":
            self._send_json(200, {"ok": True})
            return
        if self.path == "/img/demo.png":
            self.send_response(200)
            self.send_header("Content-Type", "image/png")
            self.send_header("Content-Length", str(len(SAMPLE_PNG)))
            self.end_headers()
            self.wfile.write(SAMPLE_PNG)
            return
        if self.path == "/test/state":
            with STATE.lock:
                self._send_json(
                    200,
                    {
                        "streamReplies": STATE.stream_replies,
                        "pairedCount": len(STATE.paired_devices),
                        "revokedCount": STATE.revoked_devices,
                        "wsConnected": STATE.ws_ready.is_set(),
                        "voicePrepareCalls": STATE.voice_prepare_calls,
                        "voiceSpeakCalls": STATE.voice_speak_calls,
                        "lastRunCompletedAt": STATE.last_run_completed_at,
                    },
                )
            return
        if self.path == "/api/devices/connect":
            if self.headers.get("Authorization") != f"Bearer {DEVICE_TOKEN}":
                self._send_json(401, {"error": "Unauthorized"})
                return
            ws_key = self.headers.get("Sec-WebSocket-Key", "")
            accept = base64.b64encode(
                hashlib.sha1((ws_key + "258EAFA5-E914-47DA-95CA-C5AB0DC85B11").encode("ascii")).digest()
            ).decode("ascii")
            resp = (
                "HTTP/1.1 101 Switching Protocols\r\n"
                "Upgrade: websocket\r\n"
                "Connection: Upgrade\r\n"
                f"Sec-WebSocket-Accept: {accept}\r\n\r\n"
            )
            self.connection.sendall(resp.encode("ascii"))
            STATE.ws_sock = self.connection
            STATE.ws_ready.set()
            while STATE.ws_ready.is_set():
                time.sleep(0.05)
            self.close_connection = True
            return
        if self.path == "/api/auth/capabilities":
            self._send_json(
                200,
                {
                    "passwordAuth": True,
                    "emailCode": True,
                    "registrationOpen": False,
                    "providers": [],
                },
            )
            return
        self._send_json(404, {"message": "Not found"})

    def do_POST(self):
        body = self._read_json()

        if self.path == "/rpc/health":
            self._send_json(200, {"json": {"ok": True, "version": "0.1.0"}})
            return

        if self.path == "/api/auth/sign-in/email":
            if body.get("email") == "demo@rakazo.local" and body.get("password") == "secret123":
                self._send_json(
                    200,
                    {"token": SIGNED_TOKEN, "user": {"id": "u_1", "email": "demo@rakazo.local", "name": "Alex"}},
                    extra_headers={"set-auth-token": SIGNED_TOKEN},
                )
            else:
                self._send_json(401, {"message": "Invalid email or password"})
            return

        if self.path == "/api/auth/email-otp/send-verification-otp":
            self._send_json(200, {"success": True})
            return

        if self.path == "/api/auth/sign-in/email-otp":
            self._send_json(
                200,
                {"token": SIGNED_TOKEN, "user": {"id": "u_1", "email": body.get("email", ""), "name": "Alex"}},
                extra_headers={"set-auth-token": SIGNED_TOKEN},
            )
            return

        if self.path == "/api/auth/sign-out":
            self._send_json(200, {"ok": True})
            return

        if self.path == "/api/devices/pair":
            if self.headers.get("Authorization") != f"Bearer {SIGNED_TOKEN}":
                self._send_json(401, {"error": "Unauthorized"})
                return
            with STATE.lock:
                STATE.paired_devices.append(body)
            self._send_json(201, {"deviceId": "dev_cp0_1", "userId": "u_1", "token": DEVICE_TOKEN})
            return

        if self.path == "/test/device-rpc":
            if not STATE.ws_ready.wait(timeout=5.0) or STATE.ws_sock is None:
                self._send_json(503, {"error": "device not connected"})
                return
            req_id = body.get("id", "r1")
            req_obj = body.get("request", {})
            frames = []
            with STATE.ws_lock:
                sock = STATE.ws_sock
                sock.settimeout(5.0)
                _ws_send_text(sock, json.dumps({"type": "request", "id": req_id, "request": req_obj}))
                while True:
                    op, pay = _ws_recv_frame(sock)
                    if op == 0x9:
                        continue
                    if op == 0x1:
                        msg = json.loads(pay.decode("utf-8"))
                        if msg.get("type") == "frame" and msg.get("id") == req_id:
                            fr = msg["frame"]
                            frames.append(fr)
                            if fr.get("done") or "error" in fr:
                                break
            self._send_json(200, {"frames": frames})
            return

        if not self._require_auth():
            return

        inp = body.get("json", {}) if isinstance(body, dict) else {}

        if self.path == "/rpc/me":
            with STATE.lock:
                sr = STATE.stream_replies
            self._send_json(
                200,
                {
                    "json": {
                        "userId": "u_1",
                        "email": "demo@rakazo.local",
                        "name": "Alex",
                        "spaceId": "sp_home",
                        "defaultProvider": "openrouter",
                        "defaultModel": "anthropic/claude-sonnet-4",
                        "needsModel": False,
                        "chatPreferences": {"streamReplies": sr, "composerModelPicker": False},
                    }
                },
            )
            return

        if self.path == "/rpc/preferences/update":
            cp = inp.get("chatPreferences") if isinstance(inp, dict) else None
            with STATE.lock:
                if isinstance(cp, dict) and isinstance(cp.get("streamReplies"), bool):
                    STATE.stream_replies = cp["streamReplies"]
                sr = STATE.stream_replies
            self._send_json(
                200,
                {
                    "json": {
                        "userId": "u_1",
                        "email": "demo@rakazo.local",
                        "name": "Alex",
                        "spaceId": "sp_home",
                        "chatPreferences": {"streamReplies": sr, "composerModelPicker": False},
                    }
                },
            )
            return

        if self.path == "/rpc/artifacts/get":
            self._send_json(
                200,
                {
                    "json": {
                        "id": inp.get("artifactId", "art_1"),
                        "name": "chart.png",
                        "mimeType": "image/png",
                        "size": len(SAMPLE_PNG),
                        "contentBase64": base64.b64encode(SAMPLE_PNG).decode("ascii"),
                    }
                },
            )
            return

        if self.path == "/rpc/organizations/list":
            self._send_json(
                200,
                {
                    "json": {
                        "activeOrganizationId": "org_1",
                        "organizations": [
                            {
                                "id": "org_1",
                                "name": "Personal",
                                "defaultSpaceId": "sp_home",
                                "spaceIds": ["sp_home", "sp_lab"],
                            }
                        ],
                    }
                },
            )
            return

        if self.path == "/rpc/spaces/list":
            with STATE.lock:
                ops_status = "idle" if STATE.approval_answered else "waiting_input"
                unread_ops = STATE.unread_ops
            self._send_json(
                200,
                {
                    "json": {
                        "current": {"id": "sp_home"},
                        "spaces": [
                            {
                                "id": "sp_home",
                                "name": "Home Ops",
                                "isDefault": True,
                                "bots": [
                                    {
                                        "id": "bot_ops",
                                        "name": "OpsBot",
                                        "color": "forge-orange",
                                        "pinned": True,
                                        "unread": unread_ops,
                                        "status": ops_status,
                                        "threadStatus": ops_status,
                                        "preview": "Allow OpsBot to run kubectl rollout on prod-eu?",
                                        "threadId": "th_ops",
                                        "updatedAt": "2026-11-28T11:30:00Z",
                                    },
                                    {
                                        "id": "bot_digest",
                                        "name": "Morning Digest",
                                        "color": "emerald",
                                        "pinned": True,
                                        "unread": True,
                                        "status": "idle",
                                        "preview": "3 PRs merged, 1 security alert resolved.",
                                        "threadId": "th_digest",
                                        "updatedAt": "2026-11-28T10:15:00Z",
                                    },
                                    {
                                        "id": "bot_research",
                                        "name": "Research Scout",
                                        "color": "violet",
                                        "pinned": False,
                                        "unread": False,
                                        "status": "running",
                                        "preview": "Comparing ARM64 LVGL benchmarks...",
                                        "threadId": "th_res",
                                        "updatedAt": "2026-11-28T09:50:00Z",
                                    },
                                ],
                                "groups": [
                                    {
                                        "id": "grp_standup",
                                        "name": "Engineering Room",
                                        "color": "cobalt-blue",
                                        "pinned": False,
                                        "unread": False,
                                        "members": [{"botId": "bot_ops"}, {"botId": "bot_research"}],
                                        "preview": "OpsBot: Deployment checklist updated",
                                        "threadId": "th_grp",
                                        "updatedAt": "2026-11-28T09:10:00Z",
                                    }
                                ],
                            },
                            {
                                "id": "sp_lab",
                                "name": "Hardware Lab",
                                "isDefault": False,
                                "bots": [
                                    {
                                        "id": "bot_hw",
                                        "name": "Firmware Helper",
                                        "color": "cyber-cyan",
                                        "pinned": True,
                                        "unread": False,
                                        "status": "idle",
                                        "preview": "TCA8418 keymap verified on Trixie.",
                                        "threadId": "th_hw",
                                        "updatedAt": "2026-11-28T08:00:00Z",
                                    }
                                ],
                                "groups": [],
                            },
                        ],
                    }
                },
            )
            return

        if self.path == "/rpc/runs/list":
            with STATE.lock:
                runs = []
                if not STATE.approval_answered:
                    runs.append(
                        {
                            "runId": "run_ops_1",
                            "botId": "bot_ops",
                            "botName": "OpsBot",
                            "threadId": "th_ops",
                            "status": "waiting_input",
                            "trigger": "user",
                            "promptSnippet": "Allow OpsBot to run kubectl rollout on prod-eu?",
                            "updatedAt": "2026-11-28T11:30:00Z",
                        }
                    )
            self._send_json(200, {"json": {"runs": runs}})
            return

        if self.path == "/rpc/threads/get":
            with STATE.lock:
                msgs = json.loads(json.dumps(STATE.messages))
                if STATE.approval_answered:
                    msgs[2]["blocks"][0]["status"] = "answered"
                    msgs[2]["blocks"][0]["answer"] = STATE.approval_answer
                run_obj = (
                    {"id": "run_ops_1", "status": "completed"}
                    if STATE.approval_answered
                    else {"id": "run_ops_1", "status": "waiting_input"}
                )
                cursor = STATE.seq
            self._send_json(
                200,
                {
                    "json": {
                        "threadId": "th_ops",
                        "cursor": cursor,
                        "olderCursor": 5,
                        "botId": inp.get("botId", "bot_ops"),
                        "messages": msgs,
                        "run": run_obj,
                        "activeRuns": [] if STATE.approval_answered else [run_obj],
                    }
                },
            )
            return

        if self.path == "/rpc/threads/messages":
            self._send_json(
                200,
                {
                    "json": {
                        "threadId": "th_ops",
                        "olderCursor": None,
                        "messages": [
                            {
                                "id": "msg_0",
                                "threadId": "th_ops",
                                "seq": 1,
                                "role": "bot",
                                "blocks": [{"kind": "text", "text": "OpsBot initialized and connected."}],
                            }
                        ],
                    }
                },
            )
            return

        if self.path == "/rpc/threads/markRead":
            with STATE.lock:
                STATE.unread_ops = False
            self._send_json(200, {"json": {"ok": True, "unreadAfterSeq": None}})
            return

        if self.path == "/rpc/threads/answer":
            with STATE.lock:
                STATE.approval_answered = True
                STATE.approval_answer = inp.get("answer", "allow")
            self._send_json(200, {"json": {"ok": True}})
            return

        if self.path in ("/rpc/threads/send", "/rpc/threads/followUp"):
            text = inp.get("text", "")
            with STATE.lock:
                STATE.seq += 1
                user_seq = STATE.seq
                STATE.messages.append(
                    {
                        "id": f"msg_u_{user_seq}",
                        "threadId": "th_ops",
                        "seq": user_seq,
                        "role": "user",
                        "blocks": [{"kind": "text", "text": text}],
                    }
                )

            def produce_reply():
                if text == "stream tts test":
                    time.sleep(0.05)
                    STATE.push_thread_event({"type": "run.started", "seq": user_seq + 1, "runId": "run_stts", "payload": {}})
                    STATE.push_thread_event({"type": "thread.progress", "seq": user_seq + 2, "runId": "run_stts", "payload": {"delta": "第一句已经生成完毕。"}})
                    time.sleep(0.45)
                    STATE.push_thread_event({"type": "thread.progress", "seq": user_seq + 3, "runId": "run_stts", "payload": {"delta": "第二句紧接着到达。"}})
                    with STATE.lock:
                        STATE.seq = user_seq + 4
                        bot_msg = {
                            "id": f"msg_b_{STATE.seq}",
                            "threadId": "th_ops",
                            "seq": STATE.seq,
                            "role": "bot",
                            "runId": "run_stts",
                            "blocks": [{"kind": "text", "text": "第一句已经生成完毕。第二句紧接着到达。"}],
                        }
                        STATE.messages.append(bot_msg)
                        STATE.last_run_completed_at = time.monotonic()
                    STATE.push_thread_event({"type": "thread.message.created", "seq": user_seq + 4, "runId": "run_stts", "payload": bot_msg})
                    STATE.push_thread_event({"type": "run.completed", "seq": user_seq + 5, "runId": "run_stts", "payload": {}})
                    return
                time.sleep(0.15)
                STATE.push_thread_event({"type": "run.started", "seq": user_seq + 1, "runId": "run_live", "payload": {}})
                time.sleep(0.1)
                STATE.push_thread_event(
                    {"type": "thread.progress", "seq": user_seq + 2, "payload": {"delta": "All systems "}}
                )
                time.sleep(0.1)
                STATE.push_thread_event(
                    {"type": "thread.progress", "seq": user_seq + 3, "payload": {"delta": "nominal."}}
                )
                time.sleep(0.1)
                with STATE.lock:
                    STATE.seq = user_seq + 4
                    bot_msg = {
                        "id": f"msg_b_{STATE.seq}",
                        "threadId": "th_ops",
                        "seq": STATE.seq,
                        "role": "bot",
                        "runId": "run_live",
                        "blocks": [{"kind": "text", "text": "All systems nominal. Latency 38ms."}],
                    }
                    STATE.messages.append(bot_msg)
                STATE.push_thread_event(
                    {
                        "type": "thread.message.created",
                        "seq": user_seq + 4,
                        "runId": "run_live",
                        "payload": bot_msg,
                    }
                )
                STATE.push_thread_event({"type": "run.completed", "seq": user_seq + 5, "runId": "run_live", "payload": {}})

            threading.Thread(target=produce_reply, daemon=True).start()
            self._send_json(200, {"json": {"taskId": "task_1", "runId": "run_live", "seq": user_seq}})
            return

        if self.path == "/rpc/threads/stop":
            self._send_json(200, {"json": {"ok": True}})
            return

        if self.path == "/rpc/routines/list":
            with STATE.lock:
                active = STATE.routine_active
            self._send_json(
                200,
                {
                    "json": [
                        {
                            "id": "rt_1",
                            "botId": "bot_ops",
                            "name": "Nightly Health Check",
                            "crons": ["0 2 * * *"],
                            "timezone": "Asia/Shanghai",
                            "active": active,
                            "notify": True,
                        },
                        {
                            "id": "rt_2",
                            "botId": "bot_ops",
                            "name": "Weekly Cost Digest",
                            "crons": ["0 9 * * 1"],
                            "timezone": "Asia/Shanghai",
                            "active": False,
                            "notify": True,
                        },
                    ]
                },
            )
            return

        if self.path == "/rpc/routines/update":
            with STATE.lock:
                STATE.routine_active = bool(inp.get("active", True))
            self._send_json(200, {"json": {"id": inp.get("routineId", "rt_1"), "active": STATE.routine_active}})
            return

        if self.path == "/rpc/routines/testRun":
            self._send_json(200, {"json": {"runId": "run_rt_1", "groupId": None}})
            return

        if self.path == "/rpc/voice/status":
            self._send_json(
                200,
                {
                    "json": {
                        "configured": True,
                        "ready": True,
                        "transcribe": True,
                        "provider": "openai-compatible",
                        "voiceId": "mock-voice",
                    }
                },
            )
            return

        if self.path == "/rpc/voice/prepare":
            with STATE.lock:
                STATE.voice_prepare_calls += 1
            text = str(inp.get("text", "")).strip()
            utts = [text] if text else []
            self._send_json(200, {"json": {"ready": True, "utterances": utts}})
            return

        if self.path == "/api/voice/speak":
            with STATE.lock:
                STATE.voice_speak_calls.append({"t": time.monotonic(), "text": str(body.get("text", ""))})
            # Minimal valid 44-byte + 16-byte silent WAV header
            wav = (
                b"RIFF\x34\x00\x00\x00WAVEfmt \x10\x00\x00\x00\x01\x00\x01\x00"
                b"\x80\x3e\x00\x00\x00\x7d\x00\x00\x02\x00\x10\x00data\x10\x00\x00\x00"
                + b"\x00" * 16
            )
            self.send_response(200)
            self.send_header("Content-Type", "audio/wav")
            self.send_header("Content-Length", str(len(wav)))
            self.end_headers()
            self.wfile.write(wav)
            return

        if self.path == "/rpc/agentSkills/list":
            with STATE.lock:
                items = [
                    {
                        "id": s["id"],
                        "name": s["name"],
                        "description": s["description"],
                        "source": s["source"],
                        "readOnly": s["readOnly"],
                    }
                    for s in STATE.agent_skills
                ]
            self._send_json(200, {"json": items})
            return

        if self.path == "/rpc/agentSkills/get":
            sid = str(inp.get("skillId", ""))
            nm = str(inp.get("name", "")).lower()
            with STATE.lock:
                found = next((s for s in STATE.agent_skills if (sid and s["id"] == sid) or (nm and s["name"].lower() == nm)), None)
            if not found:
                self._send_json(404, {"json": {"code": "NOT_FOUND", "message": "Skill not found"}})
                return
            self._send_json(200, {"json": {k: v for k, v in found.items() if k != "files"}})
            return

        if self.path == "/rpc/agentSkills/create":
            content = str(inp.get("content", ""))
            name = str(inp.get("name", "kandao-focus"))
            desc = str(inp.get("description", "Kandao Focus control"))
            for line in content.splitlines():
                if line.startswith("name:"):
                    name = line.split(":", 1)[1].strip()
                elif line.startswith("description:"):
                    desc = line.split(":", 1)[1].strip()
            with STATE.lock:
                rec = {
                    "id": f"skill_{len(STATE.agent_skills) + 1}",
                    "name": name,
                    "description": desc,
                    "content": content,
                    "source": "user",
                    "readOnly": False,
                    "files": {},
                    "createdAt": "2026-12-06T00:00:00Z",
                    "updatedAt": "2026-12-06T00:00:00Z",
                }
                STATE.agent_skills.append(rec)
            self._send_json(200, {"json": {k: v for k, v in rec.items() if k != "files"}})
            return

        if self.path == "/rpc/agentSkills/update":
            sid = str(inp.get("skillId", ""))
            with STATE.lock:
                found = next((s for s in STATE.agent_skills if s["id"] == sid), None)
                if not found:
                    self._send_json(404, {"json": {"code": "NOT_FOUND", "message": "Skill not found"}})
                    return
                if "content" in inp and isinstance(inp["content"], str):
                    found["content"] = inp["content"]
                    found["updatedAt"] = "2026-12-06T00:00:01Z"
                if "file" in inp and isinstance(inp["file"], dict):
                    fpath = str(inp["file"].get("path", ""))
                    fcontent = str(inp["file"].get("content", ""))
                    if fpath:
                        found["files"][fpath] = fcontent
                        found["updatedAt"] = "2026-12-06T00:00:02Z"
                out_rec = {k: v for k, v in found.items() if k != "files"}
            self._send_json(200, {"json": out_rec})
            return

        if self.path == "/api/voice/transcribe":
            b64 = str(body.get("audioBase64", "") if isinstance(body, dict) else "")
            if not b64:
                self._send_json(400, {"error": "empty audio"})
                return
            self._send_json(200, {"text": "Voice status check"})
            return

        if self.path in ("/rpc/threads/subscribe", "/rpc/notifications/subscribe"):
            is_thread = self.path == "/rpc/threads/subscribe"
            self.send_response(200)
            self.send_header("Content-Type", "text/event-stream")
            self.send_header("Cache-Control", "no-cache")
            self.send_header("Connection", "close")
            self.end_headers()
            q = []
            if is_thread:
                with STATE.lock:
                    STATE.sse_queues.append(q)
            try:
                # Initial heartbeat so client marks stream connected immediately
                self.wfile.write(b'data: {"json":{"type":"heartbeat","seq":0}}\n\n')
                self.wfile.flush()
                for _ in range(200):
                    time.sleep(0.05)
                    pending = []
                    if is_thread:
                        with STATE.lock:
                            if q:
                                pending = list(q)
                                q.clear()
                    for ev in pending:
                        frame = f"data: {json.dumps({'json': ev})}\n\n".encode("utf-8")
                        self.wfile.write(frame)
                        self.wfile.flush()
            except Exception:
                pass
            finally:
                if is_thread:
                    with STATE.lock:
                        if q in STATE.sse_queues:
                            STATE.sse_queues.remove(q)
            return

        self._send_json(404, {"json": {"code": "NOT_FOUND", "message": f"Unknown path {self.path}"}})


def main():
    port = int(sys.argv[1]) if len(sys.argv) > 1 else 18765
    srv = ThreadingHTTPServer(("127.0.0.1", port), Handler)
    print(f"MOCK_RAKAZO_READY http://127.0.0.1:{port}", flush=True)
    srv.serve_forever()


if __name__ == "__main__":
    main()
