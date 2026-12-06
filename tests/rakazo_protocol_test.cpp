#include "keyboard_keymap.h"
#include "rakazo_audio.h"
#include "rakazo_client.h"
#include "rakazo_config.h"
#include "rakazo_http.h"
#include "rakazo_kandao_skill.h"
#include "rakazo_protocol.h"

#include <sys/stat.h>
#include <unistd.h>
#include <cassert>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iostream>
#include <thread>

using namespace rakazo;

static void test_url_normalization() {
    std::string out, err;
    assert(normalize_server_url("rakazo.example.com/", out, err) && out == "https://rakazo.example.com");
    assert(normalize_server_url("http://192.168.199.10:3100/", out, err) && out == "http://192.168.199.10:3100");
    assert(normalize_server_url("http://127.0.0.1:5173", out, err) && out == "http://127.0.0.1:5173");
    assert(normalize_server_url("http://mybox.local:3100", out, err) && out == "http://mybox.local:3100");
    assert(normalize_server_url("http://100.88.1.2:3100", out, err) && out == "http://100.88.1.2:3100");
    assert(normalize_server_url("http://[::1]:3100", out, err) && out == "http://[::1]:3100");
    assert(!normalize_server_url("http://public.example.com", out, err));
    assert(!normalize_server_url("https://example.com/path", out, err));
    assert(!normalize_server_url("https://example.com:99999", out, err));
    assert(!normalize_server_url("", out, err));
    std::cout << "[PASS] test_url_normalization\n";
}

static void test_token_extraction() {
    std::vector<std::pair<std::string, std::string>> h1 = {
        {"Set-Auth-Token", "abc123.sig%2Bvalue%3D"},
    };
    assert(extract_signed_token(h1, R"({"token":"fallback"})") == "abc123.sig+value=");

    std::vector<std::pair<std::string, std::string>> h2 = {
        {"set-cookie", "__Secure-better-auth.session_token=tok%2Esig%3D; Path=/; HttpOnly"},
    };
    assert(extract_signed_token(h2, "{}") == "tok.sig=");

    std::vector<std::pair<std::string, std::string>> h3;
    assert(extract_signed_token(h3, R"({"session":{"token":"body.tok"}})") == "body.tok");
    std::cout << "[PASS] test_token_extraction\n";
}

static void test_parsers_and_sse() {
    std::string ver, err;
    assert(parse_health_response(R"({"json":{"ok":true,"version":"0.4.2"}})", ver, err));
    assert(ver == "0.4.2");

    ServerCapabilities caps;
    assert(parse_auth_capabilities(R"({"passwordAuth":true,"emailCode":true,"registrationOpen":false})", caps));
    assert(caps.password_auth && caps.email_code && !caps.registration_open);

    nlohmann::json sp = nlohmann::json::parse(R"({
        "current": {"id": "sp_1"},
        "spaces": [{
            "id": "sp_1", "name": "Home", "isDefault": true,
            "bots": [{
                "id": "bot_ops", "name": "OpsBot", "color": "emerald",
                "pinned": true, "unread": true, "status": "waiting_input",
                "preview": "Deploy ready"
            }],
            "groups": [{
                "id": "grp_1", "name": "Daily", "color": "blue",
                "pinned": false, "unread": false, "members": [{"botId":"bot_ops"}]
            }]
        }]
    })");
    std::vector<SpaceInfo> spaces;
    std::vector<ChatItem> chats;
    std::string cur_sp;
    assert(parse_spaces_response(sp, spaces, chats, cur_sp));
    assert(cur_sp == "sp_1" && spaces.size() == 1 && chats.size() == 2);
    assert(spaces[0].unread_count == 1 && spaces[0].bot_count == 1 && spaces[0].group_count == 1);
    assert(bot_color_hex(chats[0].color) == 0x00C972u);

    nlohmann::json th = nlohmann::json::parse(R"({
        "threadId": "th_1", "cursor": 10, "olderCursor": 2,
        "run": {"id": "run_9", "status": "waiting_input"},
        "messages": [
            {"id":"m1","seq":9,"role":"user","blocks":[{"kind":"text","text":"Check deploy"}]},
            {"id":"m2","seq":10,"role":"bot","runId":"run_9","blocks":[
                {"kind":"delivery","text":"hidden system text"},
                {"kind":"steps","steps":[{"label":"Run pytest","count":2}],"durationMs":1400},
                {"kind":"text","text":"**Ready** to deploy `v1.2`."},
                {"kind":"ask","title":"Run deploy.sh","question":"Allow production deploy?","approvalEffectId":"eff_1",
                 "actions":[{"id":"allow","label":"Allow"},{"id":"deny","label":"Deny"}]}
            ]}
        ]
    })");
    ThreadView tv;
    assert(parse_thread_snapshot(th, "sp_1", "bot_ops", false, tv));
    assert(tv.messages.size() == 2);
    assert(tv.messages[1].text.find("hidden") == std::string::npos);
    assert(tv.messages[1].steps_summary.find("2 steps") != std::string::npos);
    assert(tv.is_waiting_input());
    const AskPrompt *ask = find_pending_ask(tv);
    assert(ask != nullptr && ask->approval_effect_id == "eff_1" && ask->actions.size() == 2);

    // Chunked SSE parsing (split mid-frame, CRLF, heartbeat ignored)
    SseParser parser;
    int events = 0;
    bool resync = false;
    std::string stream =
        "data: {\"json\":{\"type\":\"heartbeat\",\"seq\":0}}\r\n\r\n"
        "data: {\"json\":{\"type\":\"run.started\",\"seq\":11,\"runId\":\"run_10\",\"payload\":{}}}\n\n"
        "data: {\"json\":{\"type\":\"thread.progress\",\"seq\":12,\"payload\":{\"delta\":\"Hello \"}}}\n\n"
        "data: {\"json\":{\"type\":\"thread.progress\",\"seq\":13,\"payload\":{\"delta\":\"world!\"}}}\n\n"
        "data: [DONE]\n\n";
    for (size_t i = 0; i < stream.size(); i += 7) {
        size_t n = std::min<size_t>(7, stream.size() - i);
        assert(parser.feed(stream.data() + i, n, [&](const nlohmann::json &ev) {
            events++;
            apply_thread_sse_event(tv, ev, resync);
        }));
    }
    assert(events == 3);
    assert(tv.live_progress_text == "Hello world!");
    assert(tv.cursor == 13);

    std::string md = format_markdown_compact("## Title\n- **Bold** [link](https://x.y)\n```sh\nls -la\n```");
    assert(md.find("Title") != std::string::npos);
    assert(md.find("• Bold link") != std::string::npos);
    assert(md.find("[sh]") != std::string::npos);

    auto imgs = extract_markdown_images(
        "![Titled](https://cdn.example.com/pic.png \"Nice pic\")\n"
        "![Inline](data:image/png;base64,iVBORw0KGgo=)\n"
        "![Angle](<https://cdn.example.com/a.jpg>)");
    assert(imgs.size() == 3);
    assert(imgs[0].url == "https://cdn.example.com/pic.png");
    assert(imgs[1].url.rfind("data:image/png;base64,", 0) == 0);
    assert(imgs[2].url == "https://cdn.example.com/a.jpg");
    std::cout << "[PASS] test_parsers_and_sse\n";
}

static void test_runtime_keymap_and_config() {
    std::string kpath = "/tmp/rakazo-test-keymap.map";
    {
        std::ofstream ofs(kpath);
        ofs << "# CardputerZero keymap test\n"
            << "keycode 26 = bracketleft\n"
            << "keycode 27 = bracketright # trailing comment\n"
            << "keycode 9999 = invalid_range\n";
    }
    struct tca8418_runtime_keymap km;
    int loaded = tca8418_runtime_keymap_load(&km, kpath.c_str());
    assert(loaded == 2);
    assert(std::string(tca8418_runtime_keymap_lookup(&km, 26)) == "bracketleft");
    assert(std::string(tca8418_runtime_keymap_lookup(&km, 27)) == "bracketright");
    assert(tca8418_runtime_keymap_lookup(&km, 99) == nullptr);
    unlink(kpath.c_str());

    std::string cpath = "/tmp/rakazo-test-config/config.json";
    ClientConfig cfg;
    cfg.server_url = "http://127.0.0.1:3100";
    cfg.email = "user@example.com";
    cfg.bearer_token = "signed.secret.token";
    cfg.space_id = "sp_1";
    cfg.language = "zh-CN";
    std::string err;
    assert(save_client_config(cpath, cfg, err));
    struct stat st = {};
    assert(stat(cpath.c_str(), &st) == 0);
    assert((st.st_mode & 0777) == 0600);

    ClientConfig loaded_cfg;
    assert(load_client_config(cpath, loaded_cfg));
    assert(loaded_cfg.server_url == cfg.server_url);
    assert(loaded_cfg.bearer_token == cfg.bearer_token);
    assert(loaded_cfg.language == "zh-CN");
    assert(loaded_cfg.auto_speak == true);
    assert(loaded_cfg.mic_source == "AMIC");

    // Base64, markdown images, default prefs, and voice protocol helpers
    const uint8_t raw_bytes[] = {'R', 'I', 'F', 'F', 0x01};
    std::string b64 = base64_encode(raw_bytes, sizeof(raw_bytes));
    assert(b64 == "UklGRgE=");
    std::string decoded;
    assert(base64_decode(b64, decoded) && decoded.size() == sizeof(raw_bytes) && decoded[0] == 'R' && decoded[4] == 0x01);

    assert(loaded_cfg.stream_replies == true);
    assert(loaded_cfg.show_tool_activity == true);
    assert(loaded_cfg.load_remote_images == true);
    assert(loaded_cfg.auto_allow_computer == true);

    auto imgs = extract_markdown_images(
        "See ![A](https://cdn.example.com/a.png) and ![Unsafe](http://public.example.com/x.png) "
        "and ![LAN](http://127.0.0.1:8080/b.png)\n```\n![Skip](https://skip.example/c.png)\n```");
    assert(imgs.size() == 2 && imgs[0].url == "https://cdn.example.com/a.png" && imgs[1].alt == "LAN");

    VoiceStatus vs;
    assert(parse_voice_status(nlohmann::json{{"configured", true}, {"ready", true}, {"transcribe", true}, {"provider", "openai-compatible"}}, vs));
    assert(vs.ready && vs.transcribe && vs.provider == "openai-compatible");
    bool prep_ready = false;
    std::vector<std::string> utts;
    assert(parse_voice_prepare(nlohmann::json{{"ready", true}, {"utterances", {"Hello", "World"}}}, prep_ready, utts));
    assert(prep_ready && utts.size() == 2 && utts[0] == "Hello");

    unlink(cpath.c_str());
    rmdir("/tmp/rakazo-test-config");
    std::cout << "[PASS] test_runtime_keymap_and_config\n";
}

static void test_live_client_against_mock(const std::string &server_url) {
    setenv("M5_RAKAZO_DISABLE_AUDIO_PLAYBACK", "1", 1);
    setenv("M5_RAKAZO_COMPUTER_ROOT", "/tmp/rakazo-live-test-computers", 1);
    std::string cpath = "/tmp/rakazo-live-test-cfg.json";
    unlink(cpath.c_str());

    RakazoClient client(cpath);
    client.start();

    auto wait_until = [&](auto pred, int timeout_ms) {
        auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
        while (std::chrono::steady_clock::now() < deadline) {
            if (pred(client.snapshot())) return true;
            std::this_thread::sleep_for(std::chrono::milliseconds(30));
        }
        return false;
    };

    client.test_server(server_url);
    assert(wait_until([](const ClientSnapshot &s) { return s.capabilities.healthy; }, 5000));

    client.sign_in_password(server_url, "demo@rakazo.local", "secret123");
    assert(wait_until([](const ClientSnapshot &s) {
        return s.phase == ConnectionPhase::Ready && !s.chats.empty() &&
               s.sse_notify_connected && s.device_bridge_connected;
    }, 8000));

    auto snap = client.snapshot();
    assert(!snap.waiting_runs.empty());
    assert(snap.voice.checked && snap.voice.ready && snap.voice.transcribe);

    // Verify bootstrap synced streamReplies=true and paired device via /test/state
    {
        HttpResponse st = HttpClient::request("GET", server_url + "/test/state", {}, "", 3000, 5000, []() { return false; });
        assert(st.status_code == 200);
        auto j = nlohmann::json::parse(st.body);
        assert(j["streamReplies"].get<bool>() == true);
        assert(j["pairedCount"].get<int>() == 1);
        assert(j["wsConnected"].get<bool>() == true);
    }

    // Exercise live HostComputerRequest RPCs over the outbound WebSocket bridge!
    auto device_rpc = [&](const std::string &id, const nlohmann::json &req) -> nlohmann::json {
        nlohmann::json body = {{"id", id}, {"request", req}};
        HttpResponse r = HttpClient::request(
            "POST", server_url + "/test/device-rpc",
            {"Content-Type: application/json"}, body.dump(),
            5000, 10000, []() { return false; });
        assert(r.status_code == 200);
        return nlohmann::json::parse(r.body)["frames"];
    };

    auto env_f = device_rpc("r_env", {{"botId", "bot_ops"}, {"method", "environment"}});
    assert(env_f.size() == 2 && env_f[0]["value"].contains("shell") && env_f[1]["done"] == true);

    auto prov_f = device_rpc("r_prov", {{"botId", "bot_ops"}, {"method", "provision"}});
    assert(prov_f.size() == 2 && prov_f[0]["value"]["kind"] == "desktop");

    auto run_f = device_rpc("r_run", {{"botId", "bot_ops"}, {"method", "isRunning"}});
    assert(run_f[0]["value"] == true);

    std::string hello_str = "hello cardputerzero";
    auto wr_f = device_rpc("r_wr", {
        {"botId", "bot_ops"},
        {"method", "writeFile"},
        {"file", {{"path", "sub/hi.txt"}, {"content", base64_encode(reinterpret_cast<const uint8_t *>(hello_str.data()), hello_str.size())}}},
    });
    assert(wr_f.back()["done"] == true);

    auto rd_f = device_rpc("r_rd", {{"botId", "bot_ops"}, {"method", "readFile"}, {"path", "sub/hi.txt"}});
    std::string rd_decoded;
    assert(base64_decode(rd_f[0]["value"].get<std::string>(), rd_decoded) && rd_decoded == hello_str);

    auto ex_f = device_rpc("r_ex", {
        {"botId", "bot_ops"},
        {"method", "execute"},
        {"command", {{"argv", {"/bin/sh", "-c", "cat sub/hi.txt"}}}},
    });
    std::string out_txt;
    bool got_exit0 = false;
    for (const auto &fr : ex_f) {
        if (fr.contains("value") && fr["value"].is_object()) {
            if (fr["value"].value("type", "") == "stdout") out_txt += fr["value"].value("data", "");
            if (fr["value"].value("type", "") == "exit" && fr["value"].value("code", -1) == 0) got_exit0 = true;
        }
    }
    assert(out_txt == hello_str && got_exit0);

    // Verify artifact & remote image fetching cache
    std::string art_k = client.request_artifact_image("sp_home", "bot_ops", false, "art_1");
    std::string url_k = client.request_remote_image(server_url + "/img/demo.png");
    assert(wait_until([&](const ClientSnapshot &) {
        ImageCacheEntry e1, e2;
        return client.get_cached_image(art_k, e1) && e1.status == "ready" && e1.bytes.size() > 20 &&
               client.get_cached_image(url_k, e2) && e2.status == "ready" && e2.bytes.size() > 20;
    }, 5000));

    // Open first bot chat
    client.open_chat(snap.active_space_id, "bot_ops", false);
    assert(wait_until([](const ClientSnapshot &s) {
        return s.thread.loaded && s.thread.chat_id == "bot_ops" && s.sse_thread_connected;
    }, 5000));

    // Answer pending approval card
    snap = client.snapshot();
    const AskPrompt *ask = find_pending_ask(snap.thread);
    assert(ask != nullptr);
    client.answer_ask(*ask, "allow");
    assert(wait_until([](const ClientSnapshot &s) {
        return find_pending_ask(s.thread) == nullptr;
    }, 5000));

    // Voice transcribe -> draft (edit mode)
    std::vector<uint8_t> fake_wav(64, 0x11);
    client.transcribe_wav_bytes(fake_wav, false);
    assert(wait_until([](const ClientSnapshot &s) {
        return !s.voice_transcribing && s.voice_transcript_seq > 0 &&
               s.voice_transcript_text == "Voice status check";
    }, 5000));

    // Voice transcribe -> auto-send -> receive live SSE reply (and auto-speak runs silently)
    client.transcribe_wav_bytes(fake_wav, true);
    assert(wait_until([](const ClientSnapshot &s) {
        for (const auto &m : s.thread.messages) {
            if (m.role == "bot" && m.text.find("All systems nominal") != std::string::npos) return true;
        }
        return false;
    }, 6000));

    // Manual TTS read-aloud check (verifies streaming /api/voice/speak succeeds cleanly)
    client.speak_latest_bot_reply();
    assert(wait_until([](const ClientSnapshot &s) {
        return !s.voice_preparing && !s.voice_speaking && s.voice_error.empty();
    }, 5000));

    // Streaming TTS live SSE test: verify first sentence hits /api/voice/speak BEFORE run.completed
    // and ZERO /rpc/voice/prepare round-trips are needed!
    client.send_message("stream tts test");
    assert(wait_until([](const ClientSnapshot &s) {
        for (const auto &m : s.thread.messages) {
            if (m.role == "bot" && m.text.find("第二句紧接着到达。") != std::string::npos) {
                return !s.voice_preparing && !s.voice_speaking;
            }
        }
        return false;
    }, 6000));
    {
        HttpResponse st = HttpClient::request("GET", server_url + "/test/state", {}, "", 3000, 5000, []() { return false; });
        assert(st.status_code == 200);
        auto j = nlohmann::json::parse(st.body);
        assert(j["voicePrepareCalls"].get<int>() == 0);
        auto calls = j["voiceSpeakCalls"];
        double done_at = j["lastRunCompletedAt"].get<double>();
        bool saw_first_before_done = false;
        bool saw_second = false;
        for (const auto &c : calls) {
            std::string txt = c.value("text", "");
            double t = c.value("t", 0.0);
            if (txt.find("第一句已经生成完毕") != std::string::npos && t < done_at) {
                saw_first_before_done = true;
            }
            if (txt.find("第二句紧接着到达") != std::string::npos) {
                saw_second = true;
            }
        }
        assert(saw_first_before_done && saw_second);
    }

    // Load and toggle routines
    client.load_routines("bot_ops");
    assert(wait_until([](const ClientSnapshot &s) {
        return s.routines_loaded && !s.routines.empty();
    }, 5000));
    bool was_active = client.snapshot().routines[0].active;
    client.toggle_routine(client.snapshot().routines[0].id, !was_active);
    assert(wait_until([was_active](const ClientSnapshot &s) {
        return !s.routines.empty() && s.routines[0].active == !was_active;
    }, 5000));

    // Verify Kandao Focus standalone skill was automatically upgraded on server & provisioned locally
    assert(wait_until([](const ClientSnapshot &s) {
        return s.camera_skill_status == "synced" && s.camera_skill_version == kKandaoSkillVersion;
    }, 5000));
    std::string local_ws = "/tmp/rakazo-live-test-kandao-ws";
    assert(provision_local_kandao_skill(local_ws));
    assert(access((local_ws + "/skills/kandao-focus/SKILL.md").c_str(), R_OK) == 0);
    assert(access((local_ws + "/skills/kandao-focus/scripts/kandao_focus_ctl.py").c_str(), X_OK) == 0);

    client.sign_out();
    assert(wait_until([](const ClientSnapshot &s) {
        return s.phase == ConnectionPhase::AuthRequired;
    }, 5000));

    client.shutdown();
    unlink(cpath.c_str());
    std::cout << "[PASS] test_live_client_against_mock\n";
}

static std::vector<uint8_t> make_test_wav(uint16_t channels, uint32_t sample_rate,
                                          const std::vector<int16_t> &samples,
                                          bool unpatched_header = false) {
    uint32_t data_bytes = static_cast<uint32_t>(samples.size() * 2u);
    std::vector<uint8_t> w(44u + data_bytes, 0);
    auto put16 = [&](size_t off, uint16_t v) {
        w[off] = static_cast<uint8_t>(v & 0xFFu);
        w[off + 1] = static_cast<uint8_t>((v >> 8) & 0xFFu);
    };
    auto put32 = [&](size_t off, uint32_t v) {
        w[off] = static_cast<uint8_t>(v & 0xFFu);
        w[off + 1] = static_cast<uint8_t>((v >> 8) & 0xFFu);
        w[off + 2] = static_cast<uint8_t>((v >> 16) & 0xFFu);
        w[off + 3] = static_cast<uint8_t>((v >> 24) & 0xFFu);
    };
    std::memcpy(w.data(), "RIFF", 4);
    put32(4, unpatched_header ? 0xFFFFFFFFu : (36u + data_bytes));
    std::memcpy(w.data() + 8, "WAVEfmt ", 8);
    put32(16, 16u);
    put16(20, 1u);
    put16(22, channels);
    put32(24, sample_rate);
    put32(28, sample_rate * channels * 2u);
    put16(32, static_cast<uint16_t>(channels * 2u));
    put16(34, 16u);
    std::memcpy(w.data() + 36, "data", 4);
    put32(40, unpatched_header ? 0xFFFFFFFFu : data_bytes);
    for (size_t i = 0; i < samples.size(); ++i) {
        put16(44u + i * 2u, static_cast<uint16_t>(samples[i]));
    }
    return w;
}

static void test_audio_wav_normalization() {
    // 1. Dead digital silence stays below silence gate
    std::vector<int16_t> silent(8000, 0);
    auto swav = make_test_wav(1, 16000, silent);
    float srms = process_and_measure_wav(swav);
    assert(srms < 0.000015f);

    // 2. Quiet ES8389-like DMIC speech (~8 raw counts peak, ~5.6 raw RMS, plus startup pop + DC offset)
    std::vector<int16_t> quiet(8000, 400);
    quiet[0] = 32000;  // ADC open pop click in first 80ms
    for (size_t i = 1500; i < quiet.size(); ++i) {
        double v = 8.0 * std::sin(2.0 * 3.14159265 * 440.0 * static_cast<double>(i) / 16000.0);
        quiet[i] = static_cast<int16_t>(400 + std::lround(v));
    }
    auto qwav = make_test_wav(1, 16000, quiet, true);
    float qrms = process_and_measure_wav(qwav);
    assert(qrms > 0.03f);
    assert(qwav.size() == 44u + quiet.size() * 2u);
    // Header repaired to mono 16-bit PCM
    assert(qwav[22] == 1 && qwav[23] == 0);

    // 3. Stereo phase-inverted DMIC (R == -L) is preserved via best-channel selection
    std::vector<int16_t> stereo(16000, 0);
    for (size_t i = 0; i < 8000; ++i) {
        int16_t s = static_cast<int16_t>(std::lround(10.0 * std::sin(2.0 * 3.14159265 * 500.0 * static_cast<double>(i) / 16000.0)));
        stereo[i * 2u] = s;
        stereo[i * 2u + 1u] = static_cast<int16_t>(-s);
    }
    auto stwav = make_test_wav(2, 16000, stereo);
    float strms = process_and_measure_wav(stwav);
    assert(strms > 0.04f);
    assert(stwav.size() == 44u + 8000u * 2u);
    assert(stwav[22] == 1 && stwav[23] == 0);
    std::cout << "[PASS] test_audio_wav_normalization\n";
}

static void test_streaming_tts_and_pcm_helpers() {
    // 1. StreamingReplySpeaker: first-clause low-latency split, code-fence suppression, zero-dup final tail, seal()
    StreamingReplySpeaker sp;
    auto c1 = sp.take_streaming("r1", "好的，我已经帮你检查完整个集群的运行状态，");
    assert(c1.size() == 1 && c1[0].find("集群的运行状态") != std::string::npos);

    auto c2 = sp.take_streaming(
        "r1",
        "好的，我已经帮你检查完整个集群的运行状态，所有节点都很健康。\n```bash\nkubectl get pods\n```\n最后一句还没");
    assert(c2.size() == 1 && c2[0] == "所有节点都很健康。");

    auto tail = sp.take_final(
        "r1",
        "好的，我已经帮你检查完整个集群的运行状态，所有节点都很健康。\n```bash\nkubectl get pods\n```\n最后一句已经完成。");
    assert(tail.size() == 1 && tail[0] == "最后一句已经完成。");

    StreamingReplySpeaker sp2;
    auto b1 = sp2.take_streaming("r2", "第一句。");
    assert(b1.size() == 1 && b1[0] == "第一句。");
    sp2.seal();
    assert(sp2.take_streaming("r2", "第一句。第二句。").empty());
    assert(sp2.take_final("r2", "第一句。第二句。").empty());

    assert(speakable_text("查看 [文档](https://example.com) ![图](https://a/b.png) **重点** `cmd`") ==
           "查看 文档 重点 cmd");

    // 1b. Full-width & half-width punctuation edge cases
    {
        StreamingReplySpeaker sp3;
        auto h1 = sp3.take_streaming("r3", "太好了!接下来我们看第二句?还有");
        assert(h1.size() == 2 && h1[0] == "太好了!" && h1[1] == "接下来我们看第二句?");

        StreamingReplySpeaker sp4;
        assert(sp4.take_streaming("r4", "Version 3.").empty());
        auto d1 = sp4.take_streaming("r4", "Version 3.14 is ready.");
        assert(d1.size() == 1 && d1[0] == "Version 3.14 is ready.");

        StreamingReplySpeaker sp5;
        auto q1 = sp5.take_streaming("r5", "他说「没问题。」");
        assert(q1.size() == 1 && q1[0] == "他说「没问题。」");
        auto q2 = sp5.take_streaming("r5", "他说「没问题。」接下来继续！）");
        assert(q2.size() == 1 && q2[0] == "接下来继续！）");

        StreamingReplySpeaker sp6;
        auto n1 = sp6.take_streaming("r6", "第一条检查通过\n");
        assert(n1.size() == 1 && n1[0] == "第一条检查通过");

        StreamingReplySpeaker sp7;
        assert(sp7.take_streaming("r7", "当前共处理了12:").empty());
        auto ts1 = sp7.take_streaming("r7", "当前共处理了12:30的数据,现在开始汇总");
        assert(ts1.size() == 1 && ts1[0] == "当前共处理了12:30的数据,");

        StreamingReplySpeaker sp8;
        auto fc1 = sp8.take_streaming("r8", "今天深圳天气挺不错，");
        assert(fc1.size() == 1 && fc1[0] == "今天深圳天气挺不错，");
    }

    // 2. Streaming raw PCM -> normalized WAV helper
    std::vector<int16_t> samples(4000);
    for (size_t i = 0; i < samples.size(); ++i) {
        samples[i] = static_cast<int16_t>(std::lround(12.0 * std::sin(2.0 * 3.14159265 * 440.0 * static_cast<double>(i) / 16000.0)));
    }
    std::vector<uint8_t> wav;
    float rms = normalize_pcm_to_wav(samples, 16000, wav, false);
    assert(rms > 0.04f);
    assert(wav.size() == 44u + samples.size() * 2u);
    assert(std::memcmp(wav.data(), "RIFF", 4) == 0);
    std::cout << "[PASS] test_streaming_tts_and_pcm_helpers\n";
}

int main(int argc, char **argv) {
    test_url_normalization();
    test_token_extraction();
    test_parsers_and_sse();
    test_runtime_keymap_and_config();
    test_audio_wav_normalization();
    test_streaming_tts_and_pcm_helpers();
    if (argc >= 2 && argv[1][0]) {
        test_live_client_against_mock(argv[1]);
    }
    std::cout << "ALL TESTS PASSED\n";
    return 0;
}
