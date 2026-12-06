#include "rakazo_ui.h"

#include "compat/input_keys.h"
#include "font_policy.h"
#include "rakazo_protocol.h"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <fcntl.h>
#include <fstream>
#include <poll.h>
#include <signal.h>
#include <sstream>
#include <sys/wait.h>
#include <unistd.h>

#if LV_USE_LODEPNG
extern "C" unsigned lodepng_decode32(unsigned char **out, unsigned *w, unsigned *h,
                                     const unsigned char *in, size_t insize);
#endif

#if LV_USE_SDL
#include <SDL.h>
#endif

namespace rakazo {
namespace {

constexpr int kScreenW = 320;
constexpr int kScreenH = 170;
constexpr int kHeaderH = 24;
constexpr int kQuickBarH = 23;
constexpr int kHintBarH = 21;
constexpr uint64_t kLongEscMs = 850;

// Exact CardputerZero framebuffer-local centers aligned over physical keys 4/5/6/7/8
constexpr int kQuickSlotCenters[5] = {48, 104, 160, 216, 272};
constexpr int kQuickLaneW = 54;
constexpr uint32_t kMarqueePxPerSec = 22;  // Gentle, strictly constant linear scroll speed

// Compute unclamped linear duration (ms) for LV_LABEL_LONG_SCROLL_CIRCULAR so all rows
// scroll at the exact same constant speed regardless of text length (bypassing LVGL's 10s cap).
void set_constant_marquee(lv_obj_t *lbl, const char *text, const lv_font_t *font, uint32_t px_per_sec = kMarqueePxPerSec) {
    if (!lbl || !font) return;
    const char *safe_txt = text ? text : "";
    lv_point_t sz = {0, 0};
    lv_text_get_size(&sz, safe_txt, font, 0, 0, LV_COORD_MAX, LV_TEXT_FLAG_NONE);
    int32_t sp_w = lv_font_get_glyph_width(font, ' ', ' ');
    int32_t dist = sz.x + sp_w * 3;  // Matches LVGL's LV_LABEL_WAIT_CHAR_COUNT (3 spaces)
    uint32_t speed = px_per_sec > 0 ? px_per_sec : 22u;
    uint32_t dur_ms = dist > 0 ? static_cast<uint32_t>((static_cast<uint64_t>(dist) * 1000u) / speed) : 3000u;
    if (dur_ms < 2500u) dur_ms = 2500u;
    lv_obj_set_style_anim_duration(lbl, dur_ms, 0);
    lv_label_set_long_mode(lbl, LV_LABEL_LONG_SCROLL_CIRCULAR);
    lv_label_set_text(lbl, safe_txt);
}

// Rakazo Dark UI Tokens
constexpr uint32_t kColBg        = 0x141414;
constexpr uint32_t kColHeader    = 0x1B1B1E;
constexpr uint32_t kColSurface   = 0x202024;
constexpr uint32_t kColCardFocus = 0x292019;
constexpr uint32_t kColBorder    = 0x2E2E34;
constexpr uint32_t kColAccent    = 0xFF781C;  // Rakazo Forge Orange
constexpr uint32_t kColText      = 0xF5F5F7;
constexpr uint32_t kColMuted     = 0x9C9CA8;
constexpr uint32_t kColFaint     = 0x6A6A76;
constexpr uint32_t kColUserCard  = 0x33333A;
constexpr uint32_t kColUnread    = 0x006CEB;
constexpr uint32_t kColOk        = 0x3FA266;
constexpr uint32_t kColWarn      = 0xDB941E;
constexpr uint32_t kColErr       = 0xE5484D;
constexpr uint32_t kColBarBg     = 0x18181B;

bool read_file_bytes(const std::string &path, std::vector<unsigned char> &out) {
    std::ifstream ifs(path, std::ios::binary | std::ios::ate);
    if (!ifs.is_open()) return false;
    std::streamsize sz = ifs.tellg();
    if (sz <= 0 || sz > 32 * 1024 * 1024) return false;
    ifs.seekg(0, std::ios::beg);
    out.resize(static_cast<size_t>(sz));
    return static_cast<bool>(ifs.read(reinterpret_cast<char *>(out.data()), sz));
}

std::string env_str(const char *name) {
    const char *v = std::getenv(name);
    return v ? std::string(v) : std::string();
}

void reset_box_style(lv_obj_t *obj) {
    lv_obj_set_style_border_width(obj, 0, 0);
    lv_obj_set_style_radius(obj, 0, 0);
    lv_obj_set_style_pad_all(obj, 0, 0);
    lv_obj_set_style_outline_width(obj, 0, 0);
    lv_obj_set_style_shadow_width(obj, 0, 0);
}

bool is_nav_up(const struct key_item &it) {
    return it.key_code == KEY_UP || it.key_code == KEY_F ||
           (it.utf8[0] == 'f' || it.utf8[0] == 'F');
}
bool is_nav_down(const struct key_item &it) {
    return it.key_code == KEY_DOWN || it.key_code == KEY_X ||
           (it.utf8[0] == 'x' || it.utf8[0] == 'X');
}
bool is_nav_left(const struct key_item &it) {
    return it.key_code == KEY_LEFT || it.key_code == KEY_Z ||
           (it.utf8[0] == 'z' || it.utf8[0] == 'Z');
}
bool is_nav_right(const struct key_item &it) {
    return it.key_code == KEY_RIGHT || it.key_code == KEY_C ||
           (it.utf8[0] == 'c' || it.utf8[0] == 'C');
}
bool is_enter_key(const struct key_item &it) {
    return it.key_code == KEY_ENTER || it.key_code == KEY_KPENTER ||
           it.codepoint == '\r' || it.codepoint == '\n' || it.codepoint == LV_KEY_ENTER;
}
int quick_slot_for_key(const struct key_item &it) {
    if (it.key_code == KEY_4 || (it.utf8[0] == '4' && it.utf8[1] == '\0')) return 0;
    if (it.key_code == KEY_5 || (it.utf8[0] == '5' && it.utf8[1] == '\0')) return 1;
    if (it.key_code == KEY_6 || (it.utf8[0] == '6' && it.utf8[1] == '\0')) return 2;
    if (it.key_code == KEY_7 || (it.utf8[0] == '7' && it.utf8[1] == '\0')) return 3;
    if (it.key_code == KEY_8 || (it.utf8[0] == '8' && it.utf8[1] == '\0')) return 4;
    return -1;
}

bool is_printable_utf8(const struct key_item &it) {
    if (it.utf8[0] == '\0') return false;
    unsigned char b0 = static_cast<unsigned char>(it.utf8[0]);
    if (b0 < 32 || b0 == 127) return false;
    return true;
}

}  // namespace

uint64_t RakazoApp::now_ms() {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return static_cast<uint64_t>(ts.tv_sec) * 1000u + static_cast<uint64_t>(ts.tv_nsec) / 1000000u;
}

RakazoApp::RakazoApp(RakazoClient &client, std::string exe_dir)
    : client_(client), exe_dir_(std::move(exe_dir)) {}

RakazoApp::~RakazoApp() {
#if LV_USE_TINY_TTF
    auto destroy_set = [](FontSet &fs) {
        if (fs.f14) { lv_tiny_ttf_destroy(fs.f14); fs.f14 = nullptr; }
        if (fs.f15) { lv_tiny_ttf_destroy(fs.f15); fs.f15 = nullptr; }
        if (fs.f16) { lv_tiny_ttf_destroy(fs.f16); fs.f16 = nullptr; }
    };
    destroy_set(font_latin_);
    destroy_set(font_mono_);
    destroy_set(font_sc_);
    destroy_set(font_jp_);
#endif
}

void RakazoApp::init_fonts() {
    auto load_set = [&](FontProfile prof, FontSet &fs, bool need_all_sizes) {
        if (fs.attempted) return;
        fs.attempted = true;
#if LV_USE_TINY_TTF
        std::string override_path = env_str(font_profile_environment(prof));
        auto candidates = font_candidates(prof, exe_dir_, override_path);
        for (const auto &path : candidates) {
            std::vector<unsigned char> bytes;
            if (!read_file_bytes(path, bytes)) continue;
            int base_px = need_all_sizes ? 14 : 13;
            lv_font_t *f14 = lv_tiny_ttf_create_data(bytes.data(), bytes.size(), base_px);
            if (!f14) continue;
            lv_font_t *f15 = need_all_sizes ? lv_tiny_ttf_create_data(bytes.data(), bytes.size(), 15) : nullptr;
            lv_font_t *f16 = need_all_sizes ? lv_tiny_ttf_create_data(bytes.data(), bytes.size(), 16) : nullptr;
            if (need_all_sizes && (!f15 || !f16)) {
                lv_tiny_ttf_destroy(f14);
                if (f15) lv_tiny_ttf_destroy(f15);
                if (f16) lv_tiny_ttf_destroy(f16);
                continue;
            }
            fs.data.swap(bytes);
            fs.f14 = f14;
            fs.f15 = f15;
            fs.f16 = f16;
            std::fprintf(stderr, "Rakazo font loaded (%s): %s\n",
                         font_profile_name(prof), path.c_str());
            return;
        }
#endif
        std::fprintf(stderr, "Rakazo font not found (%s); override via %s\n",
                     font_profile_name(prof), font_profile_environment(prof));
    };

    load_set(FontProfile::UiSans, font_latin_, true);
    load_set(FontProfile::TechnicalMono, font_mono_, false);
    rebuild_fonts_for_lang(ui_lang_);
}

void RakazoApp::rebuild_fonts_for_lang(UiLang lang) {
    auto load_cjk = [&](FontProfile prof, FontSet &fs) {
        if (fs.attempted) return;
        fs.attempted = true;
#if LV_USE_TINY_TTF
        std::string override_path = env_str(font_profile_environment(prof));
        auto candidates = font_candidates(prof, exe_dir_, override_path);
        for (const auto &path : candidates) {
            std::vector<unsigned char> bytes;
            if (!read_file_bytes(path, bytes)) continue;
            lv_font_t *f14 = lv_tiny_ttf_create_data(bytes.data(), bytes.size(), 14);
            lv_font_t *f15 = lv_tiny_ttf_create_data(bytes.data(), bytes.size(), 15);
            lv_font_t *f16 = lv_tiny_ttf_create_data(bytes.data(), bytes.size(), 16);
            if (!f14 || !f15 || !f16) {
                if (f14) lv_tiny_ttf_destroy(f14);
                if (f15) lv_tiny_ttf_destroy(f15);
                if (f16) lv_tiny_ttf_destroy(f16);
                continue;
            }
            fs.data.swap(bytes);
            fs.f14 = f14;
            fs.f15 = f15;
            fs.f16 = f16;
            std::fprintf(stderr, "Rakazo CJK font loaded (%s): %s\n",
                         font_profile_name(prof), path.c_str());
            return;
        }
#endif
        std::fprintf(stderr, "Rakazo CJK font missing (%s); set %s\n",
                     font_profile_name(prof), font_profile_environment(prof));
    };

    // Match regional CJK strictly to active language; in English mode load SC so
    // Chinese bot replies still render cleanly without boxes.
    lv_font_t *cjk14 = nullptr;
    lv_font_t *cjk15 = nullptr;
    lv_font_t *cjk16 = nullptr;
    if (lang == UiLang::Ja) {
        load_cjk(FontProfile::CjkJapanese, font_jp_);
        cjk14 = font_jp_.f14;
        cjk15 = font_jp_.f15;
        cjk16 = font_jp_.f16;
    } else {
        load_cjk(FontProfile::CjkSimplifiedChinese, font_sc_);
        cjk14 = font_sc_.f14;
        cjk15 = font_sc_.f15;
        cjk16 = font_sc_.f16;
#if LV_FONT_SOURCE_HAN_SANS_SC_14_CJK
        if (!cjk14) cjk14 = const_cast<lv_font_t *>(&lv_font_source_han_sans_sc_14_cjk);
        if (!cjk15) cjk15 = const_cast<lv_font_t *>(&lv_font_source_han_sans_sc_14_cjk);
        if (!cjk16) cjk16 = const_cast<lv_font_t *>(&lv_font_source_han_sans_sc_14_cjk);
#endif
    }

    if (font_latin_.f14) font_latin_.f14->fallback = cjk14;
    if (font_latin_.f15) font_latin_.f15->fallback = cjk15 ? cjk15 : cjk14;
    if (font_latin_.f16) font_latin_.f16->fallback = cjk16 ? cjk16 : cjk15;
    if (font_mono_.f14)  font_mono_.f14->fallback = cjk14;
}

const lv_font_t *RakazoApp::font_body() const {
    if (font_latin_.f15) return font_latin_.f15;
    if (ui_lang_ == UiLang::Ja && font_jp_.f15) return font_jp_.f15;
    if (font_sc_.f15) return font_sc_.f15;
#if LV_FONT_SOURCE_HAN_SANS_SC_14_CJK
    if (ui_lang_ == UiLang::ZhCn) return &lv_font_source_han_sans_sc_14_cjk;
#endif
    return &lv_font_montserrat_14;
}

const lv_font_t *RakazoApp::font_title() const {
    if (font_latin_.f16) return font_latin_.f16;
    if (ui_lang_ == UiLang::Ja && font_jp_.f16) return font_jp_.f16;
    if (font_sc_.f16) return font_sc_.f16;
#if LV_FONT_SOURCE_HAN_SANS_SC_14_CJK
    if (ui_lang_ == UiLang::ZhCn) return &lv_font_source_han_sans_sc_14_cjk;
#endif
    return &lv_font_montserrat_14;
}

const lv_font_t *RakazoApp::font_quick() const {
    if (font_latin_.f14) return font_latin_.f14;
    if (ui_lang_ == UiLang::Ja && font_jp_.f14) return font_jp_.f14;
    if (font_sc_.f14) return font_sc_.f14;
#if LV_FONT_SOURCE_HAN_SANS_SC_14_CJK
    if (ui_lang_ == UiLang::ZhCn) return &lv_font_source_han_sans_sc_14_cjk;
#endif
    return &lv_font_montserrat_14;
}

const lv_font_t *RakazoApp::font_mono() const {
    if (font_mono_.f14) return font_mono_.f14;
    return font_quick();
}

void RakazoApp::init() {
    ClientConfig cfg = client_.config();
    ui_lang_ = resolve_language(cfg.language);
    login_server_ = cfg.server_url.empty() ? "http://127.0.0.1:3100" : cfg.server_url;
    login_email_ = cfg.email;

    init_fonts();

    snap_ = client_.snapshot();
    last_revision_ = snap_.revision;

    if (!cfg.server_url.empty() && !cfg.bearer_token.empty()) {
        screen_ = Screen::Roster;
        auto_opened_roster_ = true;
        client_.connect_saved();
    } else {
        screen_ = Screen::Login;
    }

    rebuild_screen();
}

void RakazoApp::screen_key_event_cb(lv_event_t *e) {
    auto *self = static_cast<RakazoApp *>(lv_event_get_user_data(e));
    auto *item = static_cast<const struct key_item *>(lv_event_get_param(e));
    if (self && item) {
        self->handle_key(*item);
    }
}

void RakazoApp::show_toast(const std::string &text, bool is_error, uint32_t duration_ms) {
    toast_text_ = text;
    toast_is_error_ = is_error;
    toast_until_ms_ = now_ms() + duration_ms;
    if (toast_box_ && toast_label_) {
        lv_label_set_text(toast_label_, toast_text_.c_str());
        lv_obj_set_style_border_color(toast_box_, lv_color_hex(is_error ? kColErr : kColAccent), 0);
        lv_obj_clear_flag(toast_box_, LV_OBJ_FLAG_HIDDEN);
        lv_obj_move_foreground(toast_box_);
    }
}

void RakazoApp::tick() {
    uint64_t t = now_ms();
    if (esc_down_ && !esc_long_fired_ && (t - esc_down_ms_) >= kLongEscMs) {
        esc_long_fired_ = true;
        quit_requested_ = true;
        LVGL_RUN_FLAGE = 0;
        return;
    }

    if (toast_until_ms_ != 0 && t >= toast_until_ms_) {
        toast_until_ms_ = 0;
        if (toast_box_) lv_obj_add_flag(toast_box_, LV_OBJ_FLAG_HIDDEN);
    }

    if (snap_.voice_recording && snap_.voice_record_started_ms > 0) {
        int secs = static_cast<int>((t >= snap_.voice_record_started_ms)
                                        ? ((t - snap_.voice_record_started_ms) / 1000u)
                                        : 0u);
        if (secs != last_rec_seconds_ || (t - last_voice_ui_ms_) >= 140u) {
            last_rec_seconds_ = secs;
            last_voice_ui_ms_ = t;
            if (voice_bar_label_) {
                float lv = client_.live_audio_level();
                int bars = std::max(0, std::min(5, static_cast<int>(lv * 5.9f)));
                std::string meter;
                for (int b = 0; b < 5; ++b) meter += (b < bars) ? "|" : ".";
                char buf[160];
                if (!snap_.voice_partial_text.empty()) {
                    std::snprintf(buf, sizeof(buf), "● %02d:%02d [%s] %s",
                                  secs / 60, secs % 60, meter.c_str(),
                                  truncate_utf8(snap_.voice_partial_text, 44).c_str());
                } else {
                    std::snprintf(buf, sizeof(buf), "● %02d:%02d [%s] %s",
                                  secs / 60, secs % 60, meter.c_str(),
                                  ui_strings(ui_lang_).voice_rec_hint);
                }
                lv_label_set_text(voice_bar_label_, buf);
            }
            if (secs >= 29) {
                client_.finish_voice_recording(screen_ != Screen::Compose);
            }
        }
    } else {
        last_rec_seconds_ = -1;
        last_voice_ui_ms_ = 0;
    }

    ClientSnapshot next = client_.snapshot();
    if (next.revision != last_revision_) {
        last_revision_ = next.revision;
        snap_ = std::move(next);
        sync_from_snapshot();
    }
}

void RakazoApp::sync_from_snapshot() {
    // Surface voice errors as non-blocking toasts
    if (!snap_.voice_error.empty() && snap_.voice_error != last_voice_error_) {
        last_voice_error_ = snap_.voice_error;
        show_toast(truncate_utf8(snap_.voice_error, 46), true, 3200);
    } else if (snap_.voice_error.empty()) {
        last_voice_error_.clear();
    }

    // Surface voice-to-draft transcripts into Compose
    if (snap_.voice_transcript_seq > last_voice_transcript_seq_) {
        last_voice_transcript_seq_ = snap_.voice_transcript_seq;
        if (!snap_.voice_transcript_text.empty()) {
            if (screen_ == Screen::Compose && compose_ta_) {
                compose_draft_ = lv_textarea_get_text(compose_ta_);
            } else if (compose_draft_chat_id_ != snap_.thread.chat_id) {
                compose_draft_.clear();
                compose_draft_chat_id_ = snap_.thread.chat_id;
            }
            if (!compose_draft_.empty() && compose_draft_.back() != ' ' && compose_draft_.back() != '\n') {
                compose_draft_.push_back(' ');
            }
            compose_draft_ += snap_.voice_transcript_text;
            screen_ = Screen::Compose;
            rebuild_screen();
            return;
        }
    }

    // Surface incoming notification alerts as non-blocking toasts
    if (snap_.latest_alert.seq > last_alert_seq_) {
        last_alert_seq_ = snap_.latest_alert.seq;
        std::string msg = snap_.latest_alert.title;
        if (!snap_.latest_alert.body.empty()) {
            if (!msg.empty()) msg += ": ";
            msg += snap_.latest_alert.body;
        }
        if (!msg.empty()) {
            bool err = (snap_.latest_alert.kind == "failure");
            show_toast(truncate_utf8(msg, 46), err, 3500);
        }
    }

    // Automatic screen transitions on auth changes
    if (snap_.phase == ConnectionPhase::Ready && screen_ == Screen::Login && !auto_opened_roster_) {
        auto_opened_roster_ = true;
        screen_ = Screen::Roster;
        roster_index_ = 0;
        rebuild_screen();
        return;
    }
    if (snap_.phase == ConnectionPhase::AuthRequired && screen_ != Screen::Login) {
        auto_opened_roster_ = false;
        screen_ = Screen::Login;
        login_return_screen_ = Screen::Login;
        rebuild_screen();
        return;
    }

    // Avoid tearing down text widgets mid-typing on Login/Compose; refresh voice banner if Compose recording changes
    if (screen_ == Screen::Compose) {
        if (compose_ta_) compose_draft_ = lv_textarea_get_text(compose_ta_);
        if (snap_.voice_recording || snap_.voice_transcribing || voice_bar_label_ != nullptr) {
            rebuild_screen();
        }
        return;
    }
    if (screen_ == Screen::Login) {
        // Save current textarea edits before refreshing login status
        if (login_ta_server_) login_server_ = lv_textarea_get_text(login_ta_server_);
        if (login_ta_email_)  login_email_  = lv_textarea_get_text(login_ta_email_);
        if (login_ta_secret_) {
            if (login_otp_mode_) login_otp_ = lv_textarea_get_text(login_ta_secret_);
            else login_password_ = lv_textarea_get_text(login_ta_secret_);
        }
        if (snap_.capabilities.checked && !snap_.capabilities.password_auth && snap_.capabilities.email_code) {
            login_otp_mode_ = true;
        }
        rebuild_screen();
        return;
    }

    if (screen_ == Screen::Chat && chat_scroll_) {
        if (!chat_stick_bottom_) {
            chat_saved_scroll_y_ = lv_obj_get_scroll_y(chat_scroll_);
        }
    }
    rebuild_screen();
}

void RakazoApp::switch_screen(Screen next) {
    if (screen_ == Screen::Chat && next != Screen::Chat &&
        next != Screen::Compose && next != Screen::ApprovalModal && next != Screen::Routines) {
        client_.cancel_voice_recording();
        client_.stop_speaking();
        client_.close_chat();
    }
    screen_ = next;
    rebuild_screen();
}

std::vector<ChatItem> RakazoApp::visible_chats_for_active_space() const {
    std::vector<ChatItem> out;
    for (const auto &c : snap_.chats) {
        if (snap_.active_space_id.empty() || c.space_id == snap_.active_space_id) {
            out.push_back(c);
        }
    }
    return out;
}

std::string RakazoApp::active_space_title() const {
    for (const auto &sp : snap_.spaces) {
        if (sp.id == snap_.active_space_id) {
            for (const auto &org : snap_.organizations) {
                if (org.id == sp.organization_id && !org.name.empty() && org.name != sp.name) {
                    return org.name + " / " + sp.name;
                }
            }
            return sp.name;
        }
    }
    return ui_strings(ui_lang_).app_title;
}

void RakazoApp::build_header(lv_obj_t *parent,
                             const std::string &title,
                             uint32_t dot_hex,
                             const std::string &badge_text,
                             uint32_t badge_hex) {
    lv_obj_t *hdr = lv_obj_create(parent);
    reset_box_style(hdr);
    lv_obj_set_pos(hdr, 0, 0);
    lv_obj_set_size(hdr, kScreenW, kHeaderH);
    lv_obj_set_style_bg_color(hdr, lv_color_hex(kColHeader), 0);
    lv_obj_set_style_bg_opa(hdr, LV_OPA_COVER, 0);
    lv_obj_set_style_border_side(hdr, LV_BORDER_SIDE_BOTTOM, 0);
    lv_obj_set_style_border_width(hdr, 1, 0);
    lv_obj_set_style_border_color(hdr, lv_color_hex(kColBorder), 0);
    lv_obj_remove_flag(hdr, LV_OBJ_FLAG_SCROLLABLE);

    lv_obj_t *dot = lv_obj_create(hdr);
    reset_box_style(dot);
    lv_obj_set_size(dot, 7, 7);
    lv_obj_align(dot, LV_ALIGN_LEFT_MID, 7, 0);
    lv_obj_set_style_radius(dot, 4, 0);
    lv_obj_set_style_bg_color(dot, lv_color_hex(dot_hex), 0);
    lv_obj_set_style_bg_opa(dot, LV_OPA_COVER, 0);

    int badge_reserve = badge_text.empty() ? 8 : 82;
    lv_obj_t *lbl = lv_label_create(hdr);
    lv_obj_set_size(lbl, kScreenW - 19 - badge_reserve, 20);
    lv_obj_align(lbl, LV_ALIGN_LEFT_MID, 19, 0);
    lv_label_set_long_mode(lbl, LV_LABEL_LONG_DOT);
    lv_obj_set_style_text_font(lbl, font_title(), 0);
    lv_obj_set_style_text_color(lbl, lv_color_hex(kColText), 0);
    lv_label_set_text(lbl, title.c_str());

    if (!badge_text.empty()) {
        lv_obj_t *pill = lv_obj_create(hdr);
        reset_box_style(pill);
        lv_obj_set_style_bg_color(pill, lv_color_hex(badge_hex), 0);
        lv_obj_set_style_bg_opa(pill, LV_OPA_20, 0);
        lv_obj_set_style_border_width(pill, 1, 0);
        lv_obj_set_style_border_color(pill, lv_color_hex(badge_hex), 0);
        lv_obj_set_style_radius(pill, 4, 0);
        lv_obj_set_style_pad_hor(pill, 5, 0);
        lv_obj_set_style_pad_ver(pill, 1, 0);
        lv_obj_set_size(pill, LV_SIZE_CONTENT, 18);
        lv_obj_align(pill, LV_ALIGN_RIGHT_MID, -6, 0);
        lv_obj_remove_flag(pill, LV_OBJ_FLAG_SCROLLABLE);

        lv_obj_t *bl = lv_label_create(pill);
        lv_obj_set_style_text_font(bl, font_quick(), 0);
        lv_obj_set_style_text_color(bl, lv_color_hex(badge_hex), 0);
        lv_label_set_text(bl, badge_text.c_str());
        lv_obj_center(bl);
    }
}

void RakazoApp::build_quick_bar(lv_obj_t *parent, const QuickAction slots[5]) {
    lv_obj_t *bar = lv_obj_create(parent);
    reset_box_style(bar);
    lv_obj_set_pos(bar, 0, kScreenH - kQuickBarH);
    lv_obj_set_size(bar, kScreenW, kQuickBarH);
    lv_obj_set_style_bg_color(bar, lv_color_hex(kColBarBg), 0);
    lv_obj_set_style_bg_opa(bar, LV_OPA_COVER, 0);
    lv_obj_set_style_border_side(bar, LV_BORDER_SIDE_TOP, 0);
    lv_obj_set_style_border_width(bar, 1, 0);
    lv_obj_set_style_border_color(bar, lv_color_hex(kColBorder), 0);
    lv_obj_remove_flag(bar, LV_OBJ_FLAG_SCROLLABLE);

    for (int i = 0; i < 5; ++i) {
        if (!slots[i].active || !slots[i].label || !slots[i].label[0]) continue;
        int cx = kQuickSlotCenters[i];

        lv_obj_t *lbl = lv_label_create(bar);
        lv_obj_set_size(lbl, kQuickLaneW, 18);
        lv_obj_align(lbl, LV_ALIGN_LEFT_MID, cx - kQuickLaneW / 2, 0);
        lv_label_set_long_mode(lbl, LV_LABEL_LONG_CLIP);
        lv_obj_set_style_text_align(lbl, LV_TEXT_ALIGN_CENTER, 0);
        lv_obj_set_style_text_font(lbl, font_quick(), 0);
        lv_obj_set_style_text_color(lbl, lv_color_hex(slots[i].primary ? kColAccent : kColText), 0);
        lv_label_set_text(lbl, slots[i].label);
    }
}

void RakazoApp::build_hint_bar(lv_obj_t *parent, const char *hint_text) {
    lv_obj_t *bar = lv_obj_create(parent);
    reset_box_style(bar);
    lv_obj_set_pos(bar, 0, kScreenH - kHintBarH);
    lv_obj_set_size(bar, kScreenW, kHintBarH);
    lv_obj_set_style_bg_color(bar, lv_color_hex(kColBarBg), 0);
    lv_obj_set_style_bg_opa(bar, LV_OPA_COVER, 0);
    lv_obj_set_style_border_side(bar, LV_BORDER_SIDE_TOP, 0);
    lv_obj_set_style_border_width(bar, 1, 0);
    lv_obj_set_style_border_color(bar, lv_color_hex(kColBorder), 0);
    lv_obj_remove_flag(bar, LV_OBJ_FLAG_SCROLLABLE);

    lv_obj_t *lbl = lv_label_create(bar);
    lv_obj_set_width(lbl, kScreenW - 12);
    lv_obj_align(lbl, LV_ALIGN_CENTER, 0, 0);
    lv_label_set_long_mode(lbl, LV_LABEL_LONG_DOT);
    lv_obj_set_style_text_align(lbl, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_style_text_font(lbl, font_quick(), 0);
    lv_obj_set_style_text_color(lbl, lv_color_hex(kColMuted), 0);
    lv_label_set_text(lbl, hint_text);
}

void RakazoApp::build_toast_overlay(lv_obj_t *parent) {
    toast_box_ = lv_obj_create(parent);
    reset_box_style(toast_box_);
    lv_obj_set_pos(toast_box_, 8, kHeaderH + 2);
    lv_obj_set_size(toast_box_, kScreenW - 16, 22);
    lv_obj_set_style_bg_color(toast_box_, lv_color_hex(0x231F1C), 0);
    lv_obj_set_style_bg_opa(toast_box_, LV_OPA_90, 0);
    lv_obj_set_style_border_width(toast_box_, 1, 0);
    lv_obj_set_style_border_color(toast_box_, lv_color_hex(toast_is_error_ ? kColErr : kColAccent), 0);
    lv_obj_set_style_radius(toast_box_, 5, 0);
    lv_obj_remove_flag(toast_box_, LV_OBJ_FLAG_SCROLLABLE);

    toast_label_ = lv_label_create(toast_box_);
    lv_obj_set_width(toast_label_, kScreenW - 28);
    lv_obj_align(toast_label_, LV_ALIGN_LEFT_MID, 6, 0);
    lv_label_set_long_mode(toast_label_, LV_LABEL_LONG_DOT);
    lv_obj_set_style_text_font(toast_label_, font_body(), 0);
    lv_obj_set_style_text_color(toast_label_, lv_color_hex(kColText), 0);
    lv_label_set_text(toast_label_, toast_text_.c_str());

    if (toast_until_ms_ == 0 || now_ms() >= toast_until_ms_) {
        lv_obj_add_flag(toast_box_, LV_OBJ_FLAG_HIDDEN);
    }
}

void RakazoApp::rebuild_screen() {
    lv_obj_t *root = lv_screen_active();
    if (!root) return;

    lv_obj_clean(root);
    screen_images_.clear();
    reset_box_style(root);
    lv_obj_set_size(root, kScreenW, kScreenH);
    lv_obj_set_style_bg_color(root, lv_color_hex(kColBg), 0);
    lv_obj_set_style_bg_opa(root, LV_OPA_COVER, 0);
    lv_obj_remove_flag(root, LV_OBJ_FLAG_SCROLLABLE);

    // Ensure our single keyboard listener is attached
    lv_obj_remove_event_cb(root, screen_key_event_cb);
    if (LV_EVENT_KEYBOARD != 0) {
        lv_obj_add_event_cb(root, screen_key_event_cb, static_cast<lv_event_code_t>(LV_EVENT_KEYBOARD), this);
    }

    login_ta_server_ = nullptr;
    login_ta_email_ = nullptr;
    login_ta_secret_ = nullptr;
    roster_list_ = nullptr;
    chat_scroll_ = nullptr;
    compose_ta_ = nullptr;
    compose_count_lbl_ = nullptr;
    toast_box_ = nullptr;
    toast_label_ = nullptr;

    switch (screen_) {
    case Screen::Login:         build_login_screen(root); break;
    case Screen::Roster:        build_roster_screen(root); break;
    case Screen::Chat:          build_chat_screen(root); break;
    case Screen::Compose:       build_compose_screen(root); break;
    case Screen::ApprovalModal: build_approval_modal_screen(root); break;
    case Screen::Approvals:     build_approvals_screen(root); break;
    case Screen::Spaces:        build_spaces_screen(root); break;
    case Screen::Routines:      build_routines_screen(root); break;
    case Screen::Settings:      build_settings_screen(root); break;
    }

    build_toast_overlay(root);
}

void RakazoApp::build_login_screen(lv_obj_t *root) {
    const UiStrings &s = ui_strings(ui_lang_);
    std::string badge;
    uint32_t badge_col = kColAccent;
    if (snap_.busy) { badge = s.status_connecting; badge_col = kColAccent; }
    else if (snap_.capabilities.healthy) { badge = "v" + snap_.capabilities.version; badge_col = kColOk; }
    build_header(root, s.sign_in_title, kColAccent, badge, badge_col);

    auto make_field = [&](int y, const char *label, const std::string &val,
                          bool mono, bool password, bool focused, lv_obj_t **out_ta) {
        lv_obj_t *lbl = lv_label_create(root);
        lv_obj_set_pos(lbl, 6, y + 3);
        lv_obj_set_width(lbl, 66);
        lv_label_set_long_mode(lbl, LV_LABEL_LONG_DOT);
        lv_obj_set_style_text_font(lbl, font_quick(), 0);
        lv_obj_set_style_text_color(lbl, lv_color_hex(focused ? kColAccent : kColMuted), 0);
        lv_label_set_text(lbl, label);

        lv_obj_t *ta = lv_textarea_create(root);
        lv_obj_set_pos(ta, 74, y);
        lv_obj_set_size(ta, 240, 22);
        lv_textarea_set_one_line(ta, true);
        lv_textarea_set_password_mode(ta, password);
        lv_textarea_set_text(ta, val.c_str());
        lv_obj_set_style_bg_color(ta, lv_color_hex(focused ? 0x26201B : kColSurface), 0);
        lv_obj_set_style_bg_opa(ta, LV_OPA_COVER, 0);
        lv_obj_set_style_border_width(ta, 1, 0);
        lv_obj_set_style_border_color(ta, lv_color_hex(focused ? kColAccent : kColBorder), 0);
        lv_obj_set_style_radius(ta, 4, 0);
        lv_obj_set_style_pad_hor(ta, 5, 0);
        lv_obj_set_style_pad_ver(ta, 2, 0);
        lv_obj_set_style_text_font(ta, mono ? font_mono() : font_quick(), 0);
        lv_obj_set_style_text_color(ta, lv_color_hex(kColText), 0);
        lv_obj_set_style_border_color(ta, lv_color_hex(kColAccent), LV_PART_CURSOR | LV_STATE_FOCUSED);
        if (focused) {
            lv_obj_add_state(ta, LV_STATE_FOCUSED);
            lv_textarea_set_cursor_pos(ta, LV_TEXTAREA_CURSOR_LAST);
        }
        *out_ta = ta;
    };

    make_field(27, s.server_label, login_server_, true, false, login_focus_ == 0, &login_ta_server_);

    // Row 1: Auth mode toggle pill
    lv_obj_t *mode_box = lv_obj_create(root);
    reset_box_style(mode_box);
    lv_obj_set_pos(mode_box, 6, 52);
    lv_obj_set_size(mode_box, 308, 20);
    lv_obj_set_style_bg_color(mode_box, lv_color_hex(login_focus_ == 1 ? kColCardFocus : kColSurface), 0);
    lv_obj_set_style_bg_opa(mode_box, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(mode_box, 1, 0);
    lv_obj_set_style_border_color(mode_box, lv_color_hex(login_focus_ == 1 ? kColAccent : kColBorder), 0);
    lv_obj_set_style_radius(mode_box, 4, 0);
    lv_obj_remove_flag(mode_box, LV_OBJ_FLAG_SCROLLABLE);

    lv_obj_t *mode_lbl = lv_label_create(mode_box);
    lv_obj_align(mode_lbl, LV_ALIGN_LEFT_MID, 6, 0);
    lv_obj_set_style_text_font(mode_lbl, font_quick(), 0);
    lv_obj_set_style_text_color(mode_lbl, lv_color_hex(login_focus_ == 1 ? kColAccent : kColText), 0);
    lv_label_set_text(mode_lbl, login_otp_mode_ ? s.auth_mode_otp : s.auth_mode_password);

    lv_obj_t *sw_lbl = lv_label_create(mode_box);
    lv_obj_align(sw_lbl, LV_ALIGN_RIGHT_MID, -6, 0);
    lv_obj_set_style_text_font(sw_lbl, font_quick(), 0);
    lv_obj_set_style_text_color(sw_lbl, lv_color_hex(kColMuted), 0);
    lv_label_set_text(sw_lbl, "< Enter >");

    make_field(75, s.email_label, login_email_, false, false, login_focus_ == 2, &login_ta_email_);
    make_field(100,
               login_otp_mode_ ? s.otp_label : s.password_label,
               login_otp_mode_ ? login_otp_ : login_password_,
               login_otp_mode_,
               !login_otp_mode_,
               login_focus_ == 3,
               &login_ta_secret_);

    // Row 4: Action buttons + status message
    auto make_btn = [&](int x, int w, const char *text, bool focused, bool primary) {
        lv_obj_t *btn = lv_obj_create(root);
        reset_box_style(btn);
        lv_obj_set_pos(btn, x, 125);
        lv_obj_set_size(btn, w, 22);
        lv_obj_set_style_bg_color(btn, lv_color_hex(focused ? kColAccent : (primary ? 0x352216 : kColSurface)), 0);
        lv_obj_set_style_bg_opa(btn, LV_OPA_COVER, 0);
        lv_obj_set_style_border_width(btn, 1, 0);
        lv_obj_set_style_border_color(btn, lv_color_hex((focused || primary) ? kColAccent : kColBorder), 0);
        lv_obj_set_style_radius(btn, 4, 0);
        lv_obj_remove_flag(btn, LV_OBJ_FLAG_SCROLLABLE);

        lv_obj_t *bl = lv_label_create(btn);
        lv_obj_center(bl);
        lv_obj_set_style_text_font(bl, font_quick(), 0);
        lv_obj_set_style_text_color(bl, lv_color_hex(focused ? 0x141414 : kColText), 0);
        lv_label_set_text(bl, text);
    };

    const char *left_lbl = login_otp_mode_ ? s.btn_send_code : s.btn_test;
    const char *right_lbl = login_otp_mode_ ? s.btn_verify_code : s.btn_sign_in;
    make_btn(6, 74, left_lbl, login_focus_ == 4, false);
    make_btn(85, 78, right_lbl, login_focus_ == 5, true);

    std::string note = !snap_.error_message.empty() ? snap_.error_message : snap_.status_message;
    if (!note.empty()) {
        lv_obj_t *nl = lv_label_create(root);
        lv_obj_set_pos(nl, 168, 128);
        lv_obj_set_width(nl, 146);
        lv_label_set_long_mode(nl, LV_LABEL_LONG_DOT);
        lv_obj_set_style_text_font(nl, font_quick(), 0);
        lv_obj_set_style_text_color(nl, lv_color_hex(!snap_.error_message.empty() ? kColErr : kColOk), 0);
        lv_label_set_text(nl, note.c_str());
    }

    build_hint_bar(root, s.hint_form);
}

void RakazoApp::build_roster_screen(lv_obj_t *root) {
    const UiStrings &s = ui_strings(ui_lang_);
    std::string badge = s.status_offline;
    uint32_t badge_col = kColMuted;
    if (snap_.busy || snap_.phase == ConnectionPhase::Connecting) {
        badge = s.status_connecting;
        badge_col = kColAccent;
    } else if (!snap_.waiting_runs.empty()) {
        badge = std::string(s.badge_wait) + " " + std::to_string(snap_.waiting_runs.size());
        badge_col = kColWarn;
    } else if (snap_.phase == ConnectionPhase::Ready) {
        badge = snap_.sse_notify_connected ? s.status_live : "OK";
        if (snap_.device_bridge_connected) badge += "·PC";
        badge_col = kColOk;
    }
    build_header(root, active_space_title(), kColAccent, badge, badge_col);

    auto chats = visible_chats_for_active_space();
    if (roster_index_ >= static_cast<int>(chats.size())) {
        roster_index_ = std::max(0, static_cast<int>(chats.size()) - 1);
    }

    lv_obj_t *list = lv_obj_create(root);
    reset_box_style(list);
    lv_obj_set_pos(list, 0, kHeaderH);
    lv_obj_set_size(list, kScreenW, kScreenH - kHeaderH - kQuickBarH);
    lv_obj_set_style_bg_opa(list, LV_OPA_TRANSP, 0);
    lv_obj_set_style_pad_hor(list, 6, 0);
    lv_obj_set_style_pad_ver(list, 4, 0);
    lv_obj_set_style_pad_row(list, 3, 0);
    lv_obj_set_flex_flow(list, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_scrollbar_mode(list, LV_SCROLLBAR_MODE_AUTO);
    roster_list_ = list;

    if (!snap_.error_message.empty()) {
        lv_obj_t *eb = lv_obj_create(list);
        reset_box_style(eb);
        lv_obj_set_size(eb, kScreenW - 12, 20);
        lv_obj_set_style_bg_color(eb, lv_color_hex(0x2D1618), 0);
        lv_obj_set_style_bg_opa(eb, LV_OPA_COVER, 0);
        lv_obj_set_style_border_width(eb, 1, 0);
        lv_obj_set_style_border_color(eb, lv_color_hex(kColErr), 0);
        lv_obj_set_style_radius(eb, 4, 0);
        lv_obj_t *el = lv_label_create(eb);
        lv_obj_set_width(el, kScreenW - 24);
        lv_obj_align(el, LV_ALIGN_LEFT_MID, 5, 0);
        lv_label_set_long_mode(el, LV_LABEL_LONG_DOT);
        lv_obj_set_style_text_font(el, font_body(), 0);
        lv_obj_set_style_text_color(el, lv_color_hex(0xFF9592), 0);
        lv_label_set_text(el, snap_.error_message.c_str());
    }

    if (chats.empty()) {
        lv_obj_t *empty = lv_label_create(list);
        lv_obj_set_width(empty, kScreenW - 20);
        lv_obj_set_style_pad_top(empty, 36, 0);
        lv_obj_set_style_text_align(empty, LV_TEXT_ALIGN_CENTER, 0);
        lv_obj_set_style_text_font(empty, font_body(), 0);
        lv_obj_set_style_text_color(empty, lv_color_hex(kColMuted), 0);
        lv_label_set_text(empty, snap_.busy ? s.status_loading : s.status_empty_roster);
    } else {
        lv_obj_t *focused_card = nullptr;
        for (int i = 0; i < static_cast<int>(chats.size()); ++i) {
            const ChatItem &c = chats[static_cast<size_t>(i)];
            bool sel = (i == roster_index_);
            uint32_t stripe_col = bot_color_hex(c.color);
            bool is_wait = (c.status == "waiting_input" || c.thread_status == "waiting_input");
            bool is_run = (c.status == "running" || c.status == "queued" || c.status == "leased");
            bool has_dot = is_wait || is_run || c.unread;

            lv_obj_t *card = lv_obj_create(list);
            reset_box_style(card);
            lv_obj_set_size(card, kScreenW - 12, 28);
            lv_obj_set_style_bg_color(card, lv_color_hex(sel ? kColCardFocus : kColSurface), 0);
            lv_obj_set_style_bg_opa(card, LV_OPA_COVER, 0);
            lv_obj_set_style_border_width(card, 1, 0);
            lv_obj_set_style_border_color(card, lv_color_hex(sel ? kColAccent : kColBorder), 0);
            lv_obj_set_style_radius(card, 5, 0);
            lv_obj_remove_flag(card, LV_OBJ_FLAG_SCROLLABLE);

            // Colored agent identity bar on far left
            lv_obj_t *stripe = lv_obj_create(card);
            reset_box_style(stripe);
            lv_obj_set_pos(stripe, 0, 0);
            lv_obj_set_size(stripe, 4, 26);
            lv_obj_set_style_bg_color(stripe, lv_color_hex(stripe_col), 0);
            lv_obj_set_style_bg_opa(stripe, LV_OPA_COVER, 0);

            int name_x = 9;
            if (has_dot) {
                lv_obj_t *dot = lv_obj_create(card);
                reset_box_style(dot);
                lv_obj_set_size(dot, 6, 6);
                lv_obj_align(dot, LV_ALIGN_LEFT_MID, 8, 0);
                lv_obj_set_style_radius(dot, 3, 0);
                uint32_t dcol = is_wait ? kColWarn : (is_run ? kColOk : kColUnread);
                lv_obj_set_style_bg_color(dot, lv_color_hex(dcol), 0);
                lv_obj_set_style_bg_opa(dot, LV_OPA_COVER, 0);
                name_x = 18;
            }

            // Left: Agent / Group Name (strict single-line large 15px font)
            std::string title_line = c.is_group ? ("[" + std::string(s.badge_group) + "] " + c.name) : c.name;
            lv_obj_t *name_lbl = lv_label_create(card);
            lv_obj_set_size(name_lbl, 114 - name_x, 20);
            lv_obj_align(name_lbl, LV_ALIGN_LEFT_MID, name_x, 0);
            lv_label_set_long_mode(name_lbl, LV_LABEL_LONG_DOT);
            lv_obj_set_style_text_font(name_lbl, font_body(), 0);
            lv_obj_set_style_text_color(name_lbl, lv_color_hex(sel ? 0xFFFFFF : kColText), 0);
            lv_label_set_text(name_lbl, title_line.c_str());

            // Right: Latest message horizontal marquee (smooth circular scroll)
            std::string prev = !c.preview.empty() ? c.preview : c.description;
            if (prev.empty()) prev = c.is_group ? "Group" : "Ready";
            std::string clean_prev;
            clean_prev.reserve(prev.size());
            bool prev_sp = false;
            for (char ch : prev) {
                if (ch == '\n' || ch == '\r' || ch == '\t' || ch == ' ') {
                    if (!prev_sp && !clean_prev.empty()) clean_prev.push_back(' ');
                    prev_sp = true;
                } else {
                    clean_prev.push_back(ch);
                    prev_sp = false;
                }
            }
            if (clean_prev.empty()) clean_prev = "Ready";
            if (clean_prev.size() > 180u) clean_prev = truncate_utf8(clean_prev, 180u);

            lv_obj_t *prev_lbl = lv_label_create(card);
            lv_obj_set_size(prev_lbl, 176, 19);
            lv_obj_align(prev_lbl, LV_ALIGN_LEFT_MID, 124, 0);
            lv_obj_set_style_text_font(prev_lbl, font_quick(), 0);
            lv_obj_set_style_text_color(prev_lbl, lv_color_hex(sel ? 0xE4E4EE : kColMuted), 0);
            set_constant_marquee(prev_lbl, clean_prev.c_str(), font_quick());

            if (sel) focused_card = card;
        }
        if (focused_card) {
            lv_obj_scroll_to_view(focused_card, LV_ANIM_OFF);
        }
    }

    bool selected_is_bot = (!chats.empty() && roster_index_ >= 0 &&
                            roster_index_ < static_cast<int>(chats.size()) &&
                            !chats[static_cast<size_t>(roster_index_)].is_group);
    QuickAction slots[5];
    slots[0] = {s.qa_space, false, true};
    slots[1] = {s.qa_refresh, false, true};
    slots[2] = {s.qa_approvals, !snap_.waiting_runs.empty(), true};
    slots[3] = {s.qa_settings, false, true};
    slots[4] = {s.qa_routines, false, selected_is_bot};
    build_quick_bar(root, slots);
}

void RakazoApp::build_chat_screen(lv_obj_t *root) {
    const UiStrings &s = ui_strings(ui_lang_);
    const ThreadView &tv = snap_.thread;
    ClientConfig cfg = client_.config();
    uint32_t bot_col = bot_color_hex(tv.chat_color);
    voice_bar_label_ = nullptr;

    std::string badge = s.status_live;
    uint32_t badge_col = kColOk;
    if (snap_.voice_recording) {
        badge = "REC";
        badge_col = kColErr;
    } else if (snap_.voice_transcribing) {
        badge = "STT";
        badge_col = kColAccent;
    } else if (snap_.voice_speaking || snap_.voice_preparing) {
        badge = "TTS";
        badge_col = kColOk;
    } else if (tv.is_waiting_input() || find_pending_ask(tv) != nullptr) {
        badge = s.status_waiting;
        badge_col = kColWarn;
    } else if (tv.is_running()) {
        badge = s.status_working;
        badge_col = kColAccent;
    } else if (!snap_.sse_thread_connected) {
        badge = snap_.busy ? s.status_connecting : "OK";
        badge_col = snap_.busy ? kColAccent : kColMuted;
    }
    std::string chat_title = tv.chat_name.empty() ? std::string(s.app_title) : tv.chat_name;
    auto space_chats = visible_chats_for_active_space();
    if (space_chats.size() > 1) {
        int cur_idx = -1;
        for (int i = 0; i < static_cast<int>(space_chats.size()); ++i) {
            if (space_chats[static_cast<size_t>(i)].id == tv.chat_id &&
                space_chats[static_cast<size_t>(i)].is_group == tv.is_group) {
                cur_idx = i;
                break;
            }
        }
        if (cur_idx >= 0) {
            chat_title = "< " + chat_title + " " + std::to_string(cur_idx + 1) + "/" +
                         std::to_string(space_chats.size()) + " >";
        } else {
            chat_title = "< " + chat_title + " >";
        }
    }
    build_header(root, chat_title, bot_col, badge, badge_col);

    bool show_voice_bar = snap_.voice_recording || snap_.voice_transcribing ||
                          snap_.voice_preparing || snap_.voice_speaking;
    int voice_bar_h = show_voice_bar ? 23 : 0;

    lv_obj_t *scroll = lv_obj_create(root);
    reset_box_style(scroll);
    lv_obj_set_pos(scroll, 0, kHeaderH);
    lv_obj_set_size(scroll, kScreenW, kScreenH - kHeaderH - kQuickBarH - voice_bar_h);
    lv_obj_set_style_bg_opa(scroll, LV_OPA_TRANSP, 0);
    lv_obj_set_style_pad_hor(scroll, 6, 0);
    lv_obj_set_style_pad_ver(scroll, 4, 0);
    lv_obj_set_style_pad_row(scroll, 4, 0);
    lv_obj_set_flex_flow(scroll, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_scrollbar_mode(scroll, LV_SCROLLBAR_MODE_AUTO);
    chat_scroll_ = scroll;

    if (!tv.loaded) {
        lv_obj_t *ld = lv_label_create(scroll);
        lv_obj_set_width(ld, kScreenW - 16);
        lv_obj_set_style_pad_top(ld, 38, 0);
        lv_obj_set_style_text_align(ld, LV_TEXT_ALIGN_CENTER, 0);
        lv_obj_set_style_text_font(ld, font_body(), 0);
        lv_obj_set_style_text_color(ld, lv_color_hex(kColMuted), 0);
        lv_label_set_text(ld, s.status_loading);
    } else {
        if (tv.older_cursor >= 0) {
            lv_obj_t *old_lbl = lv_label_create(scroll);
            lv_obj_set_width(old_lbl, kScreenW - 16);
            lv_obj_set_style_text_align(old_lbl, LV_TEXT_ALIGN_CENTER, 0);
            lv_obj_set_style_text_font(old_lbl, font_body(), 0);
            lv_obj_set_style_text_color(old_lbl, lv_color_hex(kColFaint), 0);
            lv_label_set_text(old_lbl, tv.loading_older ? s.status_loading : s.status_older_available);
        }

        if (tv.messages.empty() && !tv.is_running()) {
            lv_obj_t *em = lv_label_create(scroll);
            lv_obj_set_width(em, kScreenW - 16);
            lv_obj_set_style_pad_top(em, 34, 0);
            lv_obj_set_style_text_align(em, LV_TEXT_ALIGN_CENTER, 0);
            lv_obj_set_style_text_font(em, font_body(), 0);
            lv_obj_set_style_text_color(em, lv_color_hex(kColMuted), 0);
            lv_label_set_text(em, s.status_empty_chat);
        }

        // Render recent messages (cap to latest 40 for snappy LVGL rendering on embedded CPU)
        size_t start_idx = tv.messages.size() > 40 ? tv.messages.size() - 40 : 0;
        for (size_t i = start_idx; i < tv.messages.size(); ++i) {
            const ChatMessage &m = tv.messages[i];
            bool is_user = (m.role == "user");

            lv_obj_t *bubble = lv_obj_create(scroll);
            reset_box_style(bubble);
            lv_obj_set_width(bubble, kScreenW - 14);
            lv_obj_set_height(bubble, LV_SIZE_CONTENT);
            lv_obj_set_flex_flow(bubble, LV_FLEX_FLOW_COLUMN);
            lv_obj_set_style_pad_row(bubble, 2, 0);
            lv_obj_set_style_pad_hor(bubble, 6, 0);
            lv_obj_set_style_pad_ver(bubble, 4, 0);
            lv_obj_set_style_radius(bubble, 5, 0);
            lv_obj_set_style_bg_color(bubble, lv_color_hex(is_user ? kColUserCard : kColSurface), 0);
            lv_obj_set_style_bg_opa(bubble, LV_OPA_COVER, 0);
            lv_obj_set_style_border_width(bubble, is_user ? 0 : 2, 0);
            lv_obj_set_style_border_side(bubble, LV_BORDER_SIDE_LEFT, 0);
            lv_obj_set_style_border_color(bubble, lv_color_hex(bot_col), 0);
            lv_obj_remove_flag(bubble, LV_OBJ_FLAG_SCROLLABLE);

            // Sender / steps header line
            std::string meta = is_user ? s.role_you : (!m.author_name.empty() ? m.author_name : (tv.chat_name.empty() ? s.role_bot : tv.chat_name));
            if (cfg.show_tool_activity && !m.steps_summary.empty()) {
                meta += "  [" + m.steps_summary + "]";
            }
            lv_obj_t *mlbl = lv_label_create(bubble);
            lv_obj_set_width(mlbl, kScreenW - 30);
            lv_label_set_long_mode(mlbl, LV_LABEL_LONG_DOT);
            lv_obj_set_style_text_font(mlbl, font_body(), 0);
            lv_obj_set_style_text_color(mlbl, lv_color_hex(is_user ? 0xC6C6D4 : bot_col), 0);
            lv_label_set_text(mlbl, meta.c_str());

            if (cfg.show_tool_activity && !m.steps_items.empty()) {
                std::string steps_txt;
                for (size_t si = 0; si < m.steps_items.size() && si < 3; ++si) {
                    if (!steps_txt.empty()) steps_txt += "\n";
                    steps_txt += "· " + m.steps_items[si];
                }
                lv_obj_t *sl = lv_label_create(bubble);
                lv_obj_set_width(sl, kScreenW - 30);
                lv_label_set_long_mode(sl, LV_LABEL_LONG_WRAP);
                lv_obj_set_style_text_font(sl, font_mono(), 0);
                lv_obj_set_style_text_color(sl, lv_color_hex(kColMuted), 0);
                lv_label_set_text(sl, steps_txt.c_str());
            }

            auto md_imgs = !m.text.empty() ? extract_markdown_images(m.text) : std::vector<MarkdownImageRef>{};
            if (!m.text.empty()) {
                std::string formatted = format_markdown_compact(m.text, cfg.load_remote_images && !md_imgs.empty());
                if (!formatted.empty()) {
                    lv_obj_t *tl = lv_label_create(bubble);
                    lv_obj_set_width(tl, kScreenW - 30);
                    lv_label_set_long_mode(tl, LV_LABEL_LONG_WRAP);
                    lv_obj_set_style_text_font(tl, font_body(), 0);
                    lv_obj_set_style_text_color(tl, lv_color_hex(kColText), 0);
                    lv_label_set_text(tl, formatted.c_str());
                }
            }

            for (const auto &im : md_imgs) {
                std::string url_copy = im.url;
                append_image_widget(
                    bubble,
                    "url:" + url_copy,
                    im.alt.empty() ? url_copy : im.alt,
                    cfg.load_remote_images,
                    [this, url_copy]() { client_.request_remote_image(url_copy); });
            }

            for (const auto &cl : m.card_lines) {
                std::string kv = cl.key + (cl.key.empty() ? "" : ": ") + cl.value;
                lv_obj_t *kl = lv_label_create(bubble);
                lv_obj_set_width(kl, kScreenW - 30);
                lv_label_set_long_mode(kl, LV_LABEL_LONG_WRAP);
                lv_obj_set_style_text_font(kl, font_mono(), 0);
                lv_obj_set_style_text_color(kl, lv_color_hex(0xD2D2DC), 0);
                lv_label_set_text(kl, kv.c_str());
            }

            for (const auto &att : m.attachments) {
                bool is_img_att = (att.kind == "image" || att.mime_type.rfind("image/", 0) == 0);
                if (is_img_att && !att.artifact_id.empty()) {
                    std::string sp = tv.space_id;
                    std::string cid = tv.chat_id;
                    bool grp = tv.is_group;
                    std::string aid = att.artifact_id;
                    append_image_widget(
                        bubble,
                        "art:" + sp + ":" + cid + ":" + aid,
                        att.name.empty() ? "image" : att.name,
                        cfg.load_remote_images,
                        [this, sp, cid, grp, aid]() { client_.request_artifact_image(sp, cid, grp, aid); });
                } else {
                    std::string at = "[" + att.kind + ": " + att.name + "]";
                    lv_obj_t *al = lv_label_create(bubble);
                    lv_obj_set_width(al, kScreenW - 30);
                    lv_label_set_long_mode(al, LV_LABEL_LONG_DOT);
                    lv_obj_set_style_text_font(al, font_mono(), 0);
                    lv_obj_set_style_text_color(al, lv_color_hex(0x7AB8FF), 0);
                    lv_label_set_text(al, at.c_str());
                }
            }

            for (const auto &ask : m.asks) {
                lv_obj_t *ac = lv_obj_create(bubble);
                reset_box_style(ac);
                lv_obj_set_width(ac, kScreenW - 30);
                lv_obj_set_height(ac, LV_SIZE_CONTENT);
                lv_obj_set_flex_flow(ac, LV_FLEX_FLOW_COLUMN);
                lv_obj_set_style_pad_all(ac, 4, 0);
                lv_obj_set_style_pad_row(ac, 2, 0);
                lv_obj_set_style_radius(ac, 4, 0);
                lv_obj_set_style_bg_color(ac, lv_color_hex(ask.answered ? 0x1A251D : 0x2A2215), 0);
                lv_obj_set_style_bg_opa(ac, LV_OPA_COVER, 0);
                lv_obj_set_style_border_width(ac, 1, 0);
                lv_obj_set_style_border_color(ac, lv_color_hex(ask.answered ? kColOk : kColWarn), 0);
                lv_obj_remove_flag(ac, LV_OBJ_FLAG_SCROLLABLE);

                std::string heading = !ask.title.empty() ? ask.title : s.ask_title_default;
                if (ask.answered) {
                    heading += std::string(" (") + s.ask_answered +
                               (ask.answer_label.empty() ? "" : (": " + ask.answer_label)) + ")";
                }
                lv_obj_t *ah = lv_label_create(ac);
                lv_obj_set_width(ah, kScreenW - 40);
                lv_label_set_long_mode(ah, LV_LABEL_LONG_WRAP);
                lv_obj_set_style_text_font(ah, font_body(), 0);
                lv_obj_set_style_text_color(ah, lv_color_hex(ask.answered ? kColOk : kColWarn), 0);
                lv_label_set_text(ah, heading.c_str());

                if (!ask.question.empty()) {
                    lv_obj_t *aq = lv_label_create(ac);
                    lv_obj_set_width(aq, kScreenW - 40);
                    lv_label_set_long_mode(aq, LV_LABEL_LONG_WRAP);
                    lv_obj_set_style_text_font(aq, font_body(), 0);
                    lv_obj_set_style_text_color(aq, lv_color_hex(kColText), 0);
                    lv_label_set_text(aq, ask.question.c_str());
                }
                if (!ask.answered && !ask.actions.empty()) {
                    std::string opts = "Enter: ";
                    for (size_t ai = 0; ai < ask.actions.size(); ++ai) {
                        if (ai > 0) opts += "  ";
                        opts += "[" + ask.actions[ai].label + "]";
                    }
                    lv_obj_t *ao = lv_label_create(ac);
                    lv_obj_set_width(ao, kScreenW - 40);
                    lv_label_set_long_mode(ao, LV_LABEL_LONG_WRAP);
                    lv_obj_set_style_text_font(ao, font_body(), 0);
                    lv_obj_set_style_text_color(ao, lv_color_hex(kColAccent), 0);
                    lv_label_set_text(ao, opts.c_str());
                }
            }

            if (m.needs_companion && m.text.empty() && m.asks.empty()) {
                lv_obj_t *cl = lv_label_create(bubble);
                lv_obj_set_width(cl, kScreenW - 30);
                lv_obj_set_style_text_font(cl, font_body(), 0);
                lv_obj_set_style_text_color(cl, lv_color_hex(kColMuted), 0);
                lv_label_set_text(cl, s.status_needs_companion);
            }
        }

        // Live streaming progress bubble
        if (tv.is_running()) {
            lv_obj_t *live = lv_obj_create(scroll);
            reset_box_style(live);
            lv_obj_set_width(live, kScreenW - 14);
            lv_obj_set_height(live, LV_SIZE_CONTENT);
            lv_obj_set_flex_flow(live, LV_FLEX_FLOW_COLUMN);
            lv_obj_set_style_pad_hor(live, 6, 0);
            lv_obj_set_style_pad_ver(live, 4, 0);
            lv_obj_set_style_pad_row(live, 2, 0);
            lv_obj_set_style_radius(live, 5, 0);
            lv_obj_set_style_bg_color(live, lv_color_hex(0x231E1A), 0);
            lv_obj_set_style_bg_opa(live, LV_OPA_COVER, 0);
            lv_obj_set_style_border_width(live, 1, 0);
            lv_obj_set_style_border_color(live, lv_color_hex(kColAccent), 0);
            lv_obj_remove_flag(live, LV_OBJ_FLAG_SCROLLABLE);

            lv_obj_t *act = lv_label_create(live);
            lv_obj_set_width(act, kScreenW - 30);
            lv_obj_set_style_text_font(act, font_body(), 0);
            lv_obj_set_style_text_color(act, lv_color_hex(kColAccent), 0);
            const char *live_hdr = (cfg.show_tool_activity && !tv.live_activity_text.empty())
                                       ? tv.live_activity_text.c_str()
                                       : s.status_working;
            lv_label_set_text(act, live_hdr);

            if (cfg.stream_replies && !tv.live_progress_text.empty()) {
                std::string live_fmt = format_markdown_compact(tv.live_progress_text);
                lv_obj_t *pl = lv_label_create(live);
                lv_obj_set_width(pl, kScreenW - 30);
                lv_label_set_long_mode(pl, LV_LABEL_LONG_WRAP);
                lv_obj_set_style_text_font(pl, font_body(), 0);
                lv_obj_set_style_text_color(pl, lv_color_hex(kColText), 0);
                lv_label_set_text(pl, live_fmt.c_str());
            }
        }

        // Send failure or run error card
        if (snap_.pending_send_failed || tv.is_failed()) {
            lv_obj_t *errb = lv_obj_create(scroll);
            reset_box_style(errb);
            lv_obj_set_width(errb, kScreenW - 14);
            lv_obj_set_height(errb, LV_SIZE_CONTENT);
            lv_obj_set_style_pad_all(errb, 5, 0);
            lv_obj_set_style_radius(errb, 4, 0);
            lv_obj_set_style_bg_color(errb, lv_color_hex(0x2D1618), 0);
            lv_obj_set_style_bg_opa(errb, LV_OPA_COVER, 0);
            lv_obj_set_style_border_width(errb, 1, 0);
            lv_obj_set_style_border_color(errb, lv_color_hex(kColErr), 0);
            lv_obj_t *el = lv_label_create(errb);
            lv_obj_set_width(el, kScreenW - 28);
            lv_label_set_long_mode(el, LV_LABEL_LONG_WRAP);
            lv_obj_set_style_text_font(el, font_body(), 0);
            lv_obj_set_style_text_color(el, lv_color_hex(0xFF9592), 0);
            std::string etext = snap_.pending_send_failed
                                    ? std::string(s.status_send_failed)
                                    : (tv.run_error.empty() ? "Run failed" : tv.run_error);
            lv_label_set_text(el, etext.c_str());
        }

        lv_obj_update_layout(scroll);
        if (chat_stick_bottom_) {
            lv_obj_scroll_to_y(scroll, LV_COORD_MAX, LV_ANIM_OFF);
        } else {
            lv_obj_scroll_to_y(scroll, chat_saved_scroll_y_, LV_ANIM_OFF);
        }
    }

    if (show_voice_bar) {
        lv_obj_t *vbar = lv_obj_create(root);
        reset_box_style(vbar);
        lv_obj_set_pos(vbar, 4, kScreenH - kQuickBarH - 22);
        lv_obj_set_size(vbar, kScreenW - 8, 21);
        uint32_t bg = snap_.voice_recording ? 0x35161A : (snap_.voice_speaking ? 0x162C20 : 0x2B2016);
        uint32_t bd = snap_.voice_recording ? kColErr : (snap_.voice_speaking ? kColOk : kColAccent);
        lv_obj_set_style_bg_color(vbar, lv_color_hex(bg), 0);
        lv_obj_set_style_bg_opa(vbar, LV_OPA_COVER, 0);
        lv_obj_set_style_border_width(vbar, 1, 0);
        lv_obj_set_style_border_color(vbar, lv_color_hex(bd), 0);
        lv_obj_set_style_radius(vbar, 4, 0);
        lv_obj_remove_flag(vbar, LV_OBJ_FLAG_SCROLLABLE);

        lv_obj_t *vl = lv_label_create(vbar);
        lv_obj_set_size(vl, kScreenW - 18, 19);
        lv_obj_align(vl, LV_ALIGN_LEFT_MID, 5, 0);
        lv_obj_set_style_text_font(vl, font_quick(), 0);
        lv_obj_set_style_text_color(vl, lv_color_hex(snap_.voice_recording ? 0xFF9C9E : (snap_.voice_speaking ? 0x7CF0A8 : kColAccent)), 0);
        if (snap_.voice_recording) {
            int secs = (snap_.voice_record_started_ms > 0 && now_ms() >= snap_.voice_record_started_ms)
                           ? static_cast<int>((now_ms() - snap_.voice_record_started_ms) / 1000u)
                           : 0;
            float lv = client_.live_audio_level();
            int bars = std::max(0, std::min(5, static_cast<int>(lv * 5.9f)));
            std::string meter;
            for (int b = 0; b < 5; ++b) meter += (b < bars) ? "|" : ".";
            char buf[160];
            if (!snap_.voice_partial_text.empty()) {
                std::snprintf(buf, sizeof(buf), "● %02d:%02d [%s] %s",
                              secs / 60, secs % 60, meter.c_str(),
                              truncate_utf8(snap_.voice_partial_text, 44).c_str());
            } else {
                std::snprintf(buf, sizeof(buf), "● %02d:%02d [%s] %s",
                              secs / 60, secs % 60, meter.c_str(), s.voice_rec_hint);
            }
            set_constant_marquee(vl, buf, font_quick());
            voice_bar_label_ = vl;
            last_rec_seconds_ = secs;
        } else if (snap_.voice_transcribing) {
            if (!snap_.voice_partial_text.empty()) {
                std::string txt = "STT: " + truncate_utf8(snap_.voice_partial_text, 48);
                set_constant_marquee(vl, txt.c_str(), font_quick());
            } else {
                set_constant_marquee(vl, s.voice_transcribing, font_quick());
            }
        } else if (snap_.voice_preparing) {
            set_constant_marquee(vl, s.voice_preparing, font_quick());
        } else {
            if (!snap_.voice_speaking_caption.empty()) {
                std::string txt = "▶ " + truncate_utf8(snap_.voice_speaking_caption, 48);
                set_constant_marquee(vl, txt.c_str(), font_quick());
            } else {
                set_constant_marquee(vl, s.voice_speaking, font_quick());
            }
        }
    }

    const AskPrompt *pending_ask = find_pending_ask(tv);
    bool has_bot_msg = false;
    for (const auto &m : tv.messages) {
        if (m.role == "bot") { has_bot_msg = true; break; }
    }
    bool stt_available = !snap_.voice.checked || snap_.voice.transcribe;
    bool tts_available = !snap_.voice.checked || snap_.voice.ready;
    bool is_tts_busy = snap_.voice_speaking || snap_.voice_preparing;

    QuickAction slots[5];
    if (snap_.voice_recording) {
        slots[0] = {s.qa_cancel, false, true};
        slots[1] = {s.qa_edit, false, true};
        slots[2] = {s.qa_send, true, true};
        slots[3] = {nullptr, false, false};
        slots[4] = {nullptr, false, false};
    } else {
        slots[0] = {s.qa_back, false, true};
        if (stt_available) {
            slots[1] = {s.qa_voice, false, !snap_.voice_transcribing};
        } else {
            slots[1] = {s.qa_older, false, tv.older_cursor >= 0};
        }
        slots[2] = {pending_ask ? s.qa_answer : s.qa_reply, true, true};
        if (tv.is_running()) {
            slots[3] = {s.qa_stop, false, true};
        } else if (snap_.pending_send_failed || (tv.is_failed() && tv.run_retryable && !tv.run_id.empty())) {
            slots[3] = {s.qa_retry, false, true};
        } else if (tv.older_cursor >= 0) {
            slots[3] = {s.qa_older, false, true};
        } else {
            slots[3] = {s.qa_refresh, false, true};
        }
        if (is_tts_busy) {
            slots[4] = {s.qa_mute, true, true};
        } else if (tts_available) {
            slots[4] = {s.qa_speak, false, has_bot_msg};
        } else {
            slots[4] = {s.qa_routines, false, !tv.is_group};
        }
    }
    build_quick_bar(root, slots);
}

void RakazoApp::build_compose_screen(lv_obj_t *root) {
    const UiStrings &s = ui_strings(ui_lang_);
    const ThreadView &tv = snap_.thread;
    voice_bar_label_ = nullptr;
    std::string heading = std::string(tv.is_running() ? s.compose_followup_title : s.compose_title) +
                          " · " + tv.chat_name;
    char cnt[24];
    std::snprintf(cnt, sizeof(cnt), "%zu", compose_draft_.size());
    std::string badge = snap_.voice_recording ? "REC" : (snap_.voice_transcribing ? "STT" : std::string(cnt));
    uint32_t badge_col = snap_.voice_recording ? kColErr : (snap_.voice_transcribing ? kColAccent : kColMuted);
    build_header(root, heading, bot_color_hex(tv.chat_color), badge, badge_col);

    lv_obj_t *ta = lv_textarea_create(root);
    lv_obj_set_pos(ta, 6, kHeaderH + 4);
    lv_obj_set_size(ta, kScreenW - 12, kScreenH - kHeaderH - kHintBarH - 8);
    lv_textarea_set_one_line(ta, false);
    lv_textarea_set_max_length(ta, 2000);
    lv_textarea_set_placeholder_text(ta, s.compose_placeholder);
    lv_textarea_set_text(ta, compose_draft_.c_str());
    lv_textarea_set_cursor_pos(ta, LV_TEXTAREA_CURSOR_LAST);
    lv_obj_set_style_bg_color(ta, lv_color_hex(kColSurface), 0);
    lv_obj_set_style_bg_opa(ta, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(ta, 1, 0);
    lv_obj_set_style_border_color(ta, lv_color_hex(snap_.voice_recording ? kColErr : kColAccent), 0);
    lv_obj_set_style_radius(ta, 5, 0);
    lv_obj_set_style_pad_all(ta, 6, 0);
    lv_obj_set_style_text_font(ta, font_body(), 0);
    lv_obj_set_style_text_color(ta, lv_color_hex(kColText), 0);
    lv_obj_add_state(ta, LV_STATE_FOCUSED);
    compose_ta_ = ta;

    if (snap_.voice_recording) {
        build_hint_bar(root, s.voice_rec_hint);
    } else if (snap_.voice_transcribing) {
        build_hint_bar(root, s.voice_transcribing);
    } else {
        build_hint_bar(root, s.hint_compose);
    }
}

void RakazoApp::build_approval_modal_screen(lv_obj_t *root) {
    const UiStrings &s = ui_strings(ui_lang_);
    std::string title = active_ask_.title.empty() ? s.ask_title_default : active_ask_.title;
    build_header(root, title, kColWarn, "ENTER", kColWarn);

    int count = static_cast<int>(active_ask_.actions.size());
    if (approval_action_index_ >= count) approval_action_index_ = std::max(0, count - 1);

    bool use_vertical_list = (count > 3);
    if (!use_vertical_list) {
        for (const auto &act : active_ask_.actions) {
            std::string txt = act.letter.empty() ? act.label : (act.letter + ". " + act.label);
            if (txt.size() > 14u) { use_vertical_list = true; break; }
        }
    }

    int body_h = use_vertical_list ? 48 : 74;
    lv_obj_t *body = lv_obj_create(root);
    reset_box_style(body);
    lv_obj_set_pos(body, 6, kHeaderH + 4);
    lv_obj_set_size(body, kScreenW - 12, body_h);
    lv_obj_set_style_bg_color(body, lv_color_hex(kColSurface), 0);
    lv_obj_set_style_bg_opa(body, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(body, 1, 0);
    lv_obj_set_style_border_color(body, lv_color_hex(kColWarn), 0);
    lv_obj_set_style_radius(body, 5, 0);
    lv_obj_set_style_pad_all(body, 5, 0);
    lv_obj_set_flex_flow(body, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_row(body, 2, 0);

    std::string desc = active_ask_.question;
    if (!active_ask_.summary.empty()) {
        if (!desc.empty()) desc += "\n";
        desc += active_ask_.summary;
    }
    if (desc.empty()) desc = s.ask_title_default;
    lv_obj_t *dl = lv_label_create(body);
    lv_obj_set_width(dl, kScreenW - 24);
    lv_label_set_long_mode(dl, LV_LABEL_LONG_WRAP);
    lv_obj_set_style_text_font(dl, font_body(), 0);
    lv_obj_set_style_text_color(dl, lv_color_hex(kColText), 0);
    lv_label_set_text(dl, desc.c_str());

    if (use_vertical_list) {
        // Scrollable full-width option rows for multi-option / long-label prompts
        int opt_y = kHeaderH + 4 + body_h + 4;
        int opt_h = kScreenH - kQuickBarH - opt_y - 2;
        lv_obj_t *olist = lv_obj_create(root);
        reset_box_style(olist);
        lv_obj_set_pos(olist, 6, opt_y);
        lv_obj_set_size(olist, kScreenW - 12, opt_h);
        lv_obj_set_style_bg_opa(olist, LV_OPA_TRANSP, 0);
        lv_obj_set_flex_flow(olist, LV_FLEX_FLOW_COLUMN);
        lv_obj_set_style_pad_row(olist, 3, 0);
        lv_obj_set_scrollbar_mode(olist, LV_SCROLLBAR_MODE_AUTO);

        lv_obj_t *focus_opt = nullptr;
        for (int i = 0; i < count; ++i) {
            const auto &act = active_ask_.actions[static_cast<size_t>(i)];
            bool sel = (i == approval_action_index_);
            bool is_deny = (act.id == "deny" || act.id == "decline");
            uint32_t accent = is_deny ? kColErr : kColAccent;

            lv_obj_t *btn = lv_obj_create(olist);
            reset_box_style(btn);
            lv_obj_set_size(btn, kScreenW - 12, 24);
            lv_obj_set_style_radius(btn, 4, 0);
            lv_obj_set_style_bg_color(btn, lv_color_hex(sel ? accent : kColSurface), 0);
            lv_obj_set_style_bg_opa(btn, LV_OPA_COVER, 0);
            lv_obj_set_style_border_width(btn, 1, 0);
            lv_obj_set_style_border_color(btn, lv_color_hex(sel ? accent : kColBorder), 0);
            lv_obj_remove_flag(btn, LV_OBJ_FLAG_SCROLLABLE);

            std::string txt = act.letter.empty() ? act.label : (act.letter + ". " + act.label);
            lv_obj_t *bl = lv_label_create(btn);
            lv_obj_set_size(bl, kScreenW - 24, 19);
            lv_obj_align(bl, LV_ALIGN_LEFT_MID, 6, 0);
            lv_obj_set_style_text_font(bl, font_quick(), 0);
            lv_obj_set_style_text_color(bl, lv_color_hex(sel ? 0x141414 : kColText), 0);
            set_constant_marquee(bl, txt.c_str(), font_quick());
            if (sel) focus_opt = btn;
        }
        if (focus_opt) lv_obj_scroll_to_view(focus_opt, LV_ANIM_OFF);
    } else {
        // Horizontal compact action buttons for <= 3 short options
        lv_obj_t *row = lv_obj_create(root);
        reset_box_style(row);
        lv_obj_set_pos(row, 6, kHeaderH + 82);
        lv_obj_set_size(row, kScreenW - 12, 36);
        lv_obj_set_style_bg_opa(row, LV_OPA_TRANSP, 0);
        lv_obj_set_flex_flow(row, LV_FLEX_FLOW_ROW);
        lv_obj_set_style_pad_column(row, 6, 0);
        lv_obj_set_flex_align(row, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);

        int btn_w = count > 0 ? std::min(102, (kScreenW - 18 - (count - 1) * 6) / count) : 90;
        for (int i = 0; i < count; ++i) {
            const auto &act = active_ask_.actions[static_cast<size_t>(i)];
            bool sel = (i == approval_action_index_);
            bool is_deny = (act.id == "deny" || act.id == "decline");
            uint32_t accent = is_deny ? kColErr : kColAccent;

            lv_obj_t *btn = lv_obj_create(row);
            reset_box_style(btn);
            lv_obj_set_size(btn, btn_w, 28);
            lv_obj_set_style_radius(btn, 5, 0);
            lv_obj_set_style_bg_color(btn, lv_color_hex(sel ? accent : kColSurface), 0);
            lv_obj_set_style_bg_opa(btn, LV_OPA_COVER, 0);
            lv_obj_set_style_border_width(btn, 1, 0);
            lv_obj_set_style_border_color(btn, lv_color_hex(sel ? accent : kColBorder), 0);
            lv_obj_remove_flag(btn, LV_OBJ_FLAG_SCROLLABLE);

            std::string txt = act.letter.empty() ? act.label : (act.letter + ". " + act.label);
            lv_obj_t *bl = lv_label_create(btn);
            lv_obj_set_size(bl, btn_w - 6, 19);
            lv_label_set_long_mode(bl, LV_LABEL_LONG_DOT);
            lv_obj_set_style_text_align(bl, LV_TEXT_ALIGN_CENTER, 0);
            lv_obj_center(bl);
            lv_obj_set_style_text_font(bl, font_body(), 0);
            lv_obj_set_style_text_color(bl, lv_color_hex(sel ? 0x141414 : kColText), 0);
            lv_label_set_text(bl, txt.c_str());
        }
    }

    QuickAction slots[5];
    slots[0] = {s.qa_back, false, true};
    slots[2] = {s.qa_confirm, true, count > 0};
    build_quick_bar(root, slots);
}

void RakazoApp::build_approvals_screen(lv_obj_t *root) {
    const UiStrings &s = ui_strings(ui_lang_);
    std::string cnt = std::to_string(snap_.waiting_runs.size());
    build_header(root, s.approvals_title, kColWarn, cnt, snap_.waiting_runs.empty() ? kColMuted : kColWarn);

    lv_obj_t *list = lv_obj_create(root);
    reset_box_style(list);
    lv_obj_set_pos(list, 0, kHeaderH);
    lv_obj_set_size(list, kScreenW, kScreenH - kHeaderH - kQuickBarH);
    lv_obj_set_style_bg_opa(list, LV_OPA_TRANSP, 0);
    lv_obj_set_style_pad_hor(list, 6, 0);
    lv_obj_set_style_pad_ver(list, 4, 0);
    lv_obj_set_style_pad_row(list, 3, 0);
    lv_obj_set_flex_flow(list, LV_FLEX_FLOW_COLUMN);

    if (snap_.waiting_runs.empty()) {
        lv_obj_t *em = lv_label_create(list);
        lv_obj_set_width(em, kScreenW - 16);
        lv_obj_set_style_pad_top(em, 38, 0);
        lv_obj_set_style_text_align(em, LV_TEXT_ALIGN_CENTER, 0);
        lv_obj_set_style_text_font(em, font_body(), 0);
        lv_obj_set_style_text_color(em, lv_color_hex(kColMuted), 0);
        lv_label_set_text(em, s.approvals_empty);
    } else {
        if (approvals_index_ >= static_cast<int>(snap_.waiting_runs.size())) {
            approvals_index_ = static_cast<int>(snap_.waiting_runs.size()) - 1;
        }
        lv_obj_t *focus = nullptr;
        for (int i = 0; i < static_cast<int>(snap_.waiting_runs.size()); ++i) {
            const auto &r = snap_.waiting_runs[static_cast<size_t>(i)];
            bool sel = (i == approvals_index_);
            lv_obj_t *card = lv_obj_create(list);
            reset_box_style(card);
            lv_obj_set_size(card, kScreenW - 12, 38);
            lv_obj_set_style_bg_color(card, lv_color_hex(sel ? kColCardFocus : kColSurface), 0);
            lv_obj_set_style_bg_opa(card, LV_OPA_COVER, 0);
            lv_obj_set_style_border_width(card, 1, 0);
            lv_obj_set_style_border_color(card, lv_color_hex(sel ? kColWarn : kColBorder), 0);
            lv_obj_set_style_radius(card, 5, 0);
            lv_obj_remove_flag(card, LV_OBJ_FLAG_SCROLLABLE);

            std::string name = !r.group_name.empty() ? r.group_name : r.bot_name;
            lv_obj_t *nl = lv_label_create(card);
            lv_obj_set_pos(nl, 8, 2);
            lv_obj_set_width(nl, 240);
            lv_label_set_long_mode(nl, LV_LABEL_LONG_DOT);
            lv_obj_set_style_text_font(nl, font_body(), 0);
            lv_obj_set_style_text_color(nl, lv_color_hex(kColWarn), 0);
            lv_label_set_text(nl, name.c_str());

            lv_obj_t *pl = lv_label_create(card);
            lv_obj_set_pos(pl, 8, 20);
            lv_obj_set_size(pl, 290, 18);
            lv_obj_set_style_text_font(pl, font_quick(), 0);
            lv_obj_set_style_text_color(pl, lv_color_hex(kColText), 0);
            set_constant_marquee(pl, r.prompt_snippet.empty() ? s.ask_title_default : r.prompt_snippet.c_str(), font_quick());

            if (sel) focus = card;
        }
        if (focus) lv_obj_scroll_to_view(focus, LV_ANIM_OFF);
    }

    QuickAction slots[5];
    slots[0] = {s.qa_back, false, true};
    slots[1] = {s.qa_refresh, false, true};
    slots[2] = {s.qa_answer, true, !snap_.waiting_runs.empty()};
    build_quick_bar(root, slots);
}

void RakazoApp::build_spaces_screen(lv_obj_t *root) {
    const UiStrings &s = ui_strings(ui_lang_);
    build_header(root, s.spaces_title, kColAccent, std::to_string(snap_.spaces.size()), kColMuted);

    lv_obj_t *list = lv_obj_create(root);
    reset_box_style(list);
    lv_obj_set_pos(list, 0, kHeaderH);
    lv_obj_set_size(list, kScreenW, kScreenH - kHeaderH - kQuickBarH);
    lv_obj_set_style_bg_opa(list, LV_OPA_TRANSP, 0);
    lv_obj_set_style_pad_hor(list, 6, 0);
    lv_obj_set_style_pad_ver(list, 4, 0);
    lv_obj_set_style_pad_row(list, 3, 0);
    lv_obj_set_flex_flow(list, LV_FLEX_FLOW_COLUMN);

    if (spaces_index_ >= static_cast<int>(snap_.spaces.size())) {
        spaces_index_ = std::max(0, static_cast<int>(snap_.spaces.size()) - 1);
    }
    lv_obj_t *focus = nullptr;
    for (int i = 0; i < static_cast<int>(snap_.spaces.size()); ++i) {
        const auto &sp = snap_.spaces[static_cast<size_t>(i)];
        bool sel = (i == spaces_index_);
        bool active = (sp.id == snap_.active_space_id);

        lv_obj_t *card = lv_obj_create(list);
        reset_box_style(card);
        lv_obj_set_size(card, kScreenW - 12, 30);
        lv_obj_set_style_bg_color(card, lv_color_hex(sel ? kColCardFocus : kColSurface), 0);
        lv_obj_set_style_bg_opa(card, LV_OPA_COVER, 0);
        lv_obj_set_style_border_width(card, 1, 0);
        lv_obj_set_style_border_color(card, lv_color_hex(sel ? kColAccent : kColBorder), 0);
        lv_obj_set_style_radius(card, 5, 0);
        lv_obj_remove_flag(card, LV_OBJ_FLAG_SCROLLABLE);

        std::string label = (active ? "* " : "  ") + sp.name;
        for (const auto &org : snap_.organizations) {
            if (org.id == sp.organization_id && !org.name.empty() && org.name != sp.name) {
                label += " (" + org.name + ")";
                break;
            }
        }
        lv_obj_t *nl = lv_label_create(card);
        lv_obj_set_width(nl, 210);
        lv_obj_align(nl, LV_ALIGN_LEFT_MID, 6, 0);
        lv_label_set_long_mode(nl, LV_LABEL_LONG_DOT);
        lv_obj_set_style_text_font(nl, font_body(), 0);
        lv_obj_set_style_text_color(nl, lv_color_hex(active ? kColAccent : kColText), 0);
        lv_label_set_text(nl, label.c_str());

        char meta[40];
        std::snprintf(meta, sizeof(meta), "%dB %dG%s", sp.bot_count, sp.group_count,
                      sp.unread_count > 0 ? " ●" : "");
        lv_obj_t *ml = lv_label_create(card);
        lv_obj_align(ml, LV_ALIGN_RIGHT_MID, -6, 0);
        lv_obj_set_style_text_font(ml, font_mono(), 0);
        lv_obj_set_style_text_color(ml, lv_color_hex(sp.unread_count > 0 ? kColUnread : kColMuted), 0);
        lv_label_set_text(ml, meta);

        if (sel) focus = card;
    }
    if (focus) lv_obj_scroll_to_view(focus, LV_ANIM_OFF);

    QuickAction slots[5];
    slots[0] = {s.qa_back, false, true};
    slots[1] = {s.qa_refresh, false, true};
    build_quick_bar(root, slots);
}

void RakazoApp::build_routines_screen(lv_obj_t *root) {
    const UiStrings &s = ui_strings(ui_lang_);
    build_header(root, s.routines_title, kColAccent,
                 snap_.routines_loaded ? std::to_string(snap_.routines.size()) : s.status_connecting,
                 kColMuted);

    lv_obj_t *list = lv_obj_create(root);
    reset_box_style(list);
    lv_obj_set_pos(list, 0, kHeaderH);
    lv_obj_set_size(list, kScreenW, kScreenH - kHeaderH - kQuickBarH);
    lv_obj_set_style_bg_opa(list, LV_OPA_TRANSP, 0);
    lv_obj_set_style_pad_hor(list, 6, 0);
    lv_obj_set_style_pad_ver(list, 4, 0);
    lv_obj_set_style_pad_row(list, 3, 0);
    lv_obj_set_flex_flow(list, LV_FLEX_FLOW_COLUMN);

    if (!snap_.routines_loaded) {
        lv_obj_t *ld = lv_label_create(list);
        lv_obj_set_width(ld, kScreenW - 16);
        lv_obj_set_style_pad_top(ld, 38, 0);
        lv_obj_set_style_text_align(ld, LV_TEXT_ALIGN_CENTER, 0);
        lv_obj_set_style_text_font(ld, font_body(), 0);
        lv_obj_set_style_text_color(ld, lv_color_hex(kColMuted), 0);
        lv_label_set_text(ld, s.status_loading);
    } else if (snap_.routines.empty()) {
        lv_obj_t *em = lv_label_create(list);
        lv_obj_set_width(em, kScreenW - 16);
        lv_obj_set_style_pad_top(em, 38, 0);
        lv_obj_set_style_text_align(em, LV_TEXT_ALIGN_CENTER, 0);
        lv_obj_set_style_text_font(em, font_body(), 0);
        lv_obj_set_style_text_color(em, lv_color_hex(kColMuted), 0);
        lv_label_set_text(em, s.routines_empty);
    } else {
        if (routines_index_ >= static_cast<int>(snap_.routines.size())) {
            routines_index_ = static_cast<int>(snap_.routines.size()) - 1;
        }
        lv_obj_t *focus = nullptr;
        for (int i = 0; i < static_cast<int>(snap_.routines.size()); ++i) {
            const auto &r = snap_.routines[static_cast<size_t>(i)];
            bool sel = (i == routines_index_);

            lv_obj_t *card = lv_obj_create(list);
            reset_box_style(card);
            lv_obj_set_size(card, kScreenW - 12, 38);
            lv_obj_set_style_bg_color(card, lv_color_hex(sel ? kColCardFocus : kColSurface), 0);
            lv_obj_set_style_bg_opa(card, LV_OPA_COVER, 0);
            lv_obj_set_style_border_width(card, 1, 0);
            lv_obj_set_style_border_color(card, lv_color_hex(sel ? kColAccent : kColBorder), 0);
            lv_obj_set_style_radius(card, 5, 0);
            lv_obj_remove_flag(card, LV_OBJ_FLAG_SCROLLABLE);

            lv_obj_t *nl = lv_label_create(card);
            lv_obj_set_pos(nl, 8, 2);
            lv_obj_set_width(nl, 240);
            lv_label_set_long_mode(nl, LV_LABEL_LONG_DOT);
            lv_obj_set_style_text_font(nl, font_body(), 0);
            lv_obj_set_style_text_color(nl, lv_color_hex(kColText), 0);
            lv_label_set_text(nl, r.name.c_str());

            lv_obj_t *st = lv_label_create(card);
            lv_obj_align(st, LV_ALIGN_TOP_RIGHT, -6, 3);
            lv_obj_set_style_text_font(st, font_quick(), 0);
            lv_obj_set_style_text_color(st, lv_color_hex(r.active ? kColOk : kColFaint), 0);
            lv_label_set_text(st, r.active ? s.badge_active : s.badge_paused);

            lv_obj_t *cl = lv_label_create(card);
            lv_obj_set_pos(cl, 8, 20);
            lv_obj_set_width(cl, 290);
            lv_label_set_long_mode(cl, LV_LABEL_LONG_DOT);
            lv_obj_set_style_text_font(cl, font_mono(), 0);
            lv_obj_set_style_text_color(cl, lv_color_hex(kColMuted), 0);
            lv_label_set_text(cl, r.crons.empty() ? r.prompt.c_str() : r.crons.c_str());

            if (sel) focus = card;
        }
        if (focus) lv_obj_scroll_to_view(focus, LV_ANIM_OFF);
    }

    bool has_r = !snap_.routines.empty();
    QuickAction slots[5];
    slots[0] = {s.qa_back, false, true};
    slots[1] = {s.qa_refresh, false, true};
    slots[2] = {s.qa_toggle, false, has_r};
    slots[3] = {s.qa_run_now, true, has_r};
    build_quick_bar(root, slots);
}

void RakazoApp::build_settings_screen(lv_obj_t *root) {
    const UiStrings &s = ui_strings(ui_lang_);
    ClientConfig cfg = client_.config();
    build_header(root, s.settings_title, kColAccent,
                 snap_.phase == ConnectionPhase::Ready ? s.status_live : s.status_offline,
                 snap_.phase == ConnectionPhase::Ready ? kColOk : kColMuted);

    lv_obj_t *list = lv_obj_create(root);
    reset_box_style(list);
    lv_obj_set_pos(list, 0, kHeaderH);
    lv_obj_set_size(list, kScreenW, kScreenH - kHeaderH - kQuickBarH);
    lv_obj_set_style_bg_opa(list, LV_OPA_TRANSP, 0);
    lv_obj_set_style_pad_hor(list, 6, 0);
    lv_obj_set_style_pad_ver(list, 4, 0);
    lv_obj_set_style_pad_row(list, 3, 0);
    lv_obj_set_flex_flow(list, LV_FLEX_FLOW_COLUMN);

    std::string voice_summary = s.voice_not_ready;
    if (snap_.voice.ready && snap_.voice.transcribe) voice_summary = "TTS + STT";
    else if (snap_.voice.ready) voice_summary = "TTS";
    else if (snap_.voice.transcribe) voice_summary = "STT";

    std::string pc_summary = s.pc_off;
    if (cfg.auto_allow_computer) {
        if (snap_.device_bridge_connected) {
            pc_summary = std::string(s.pc_connected) + " · " +
                         (snap_.device_bridge_name.empty() ? "PC" : snap_.device_bridge_name);
        } else if (snap_.device_bridge_status == "pairing" || snap_.device_bridge_status == "connecting") {
            pc_summary = s.pc_pairing;
        } else if (!snap_.device_bridge_error.empty()) {
            pc_summary = snap_.device_bridge_error;
        } else {
            pc_summary = s.val_on;
        }
    }

    std::string skill_summary = s.val_off;
    bool skill_accent = false;
    if (cfg.sync_camera_skill) {
        if (snap_.camera_skill_status == "synced") {
            skill_summary = std::string(s.skill_synced) + " " + snap_.camera_skill_version;
            skill_accent = true;
        } else if (snap_.camera_skill_status == "syncing") {
            skill_summary = s.skill_syncing;
        } else if (snap_.camera_skill_status == "error" && !snap_.camera_skill_error.empty()) {
            skill_summary = snap_.camera_skill_error;
        } else {
            skill_summary = std::string(s.skill_local) + " " + snap_.camera_skill_version;
            skill_accent = true;
        }
    }

    struct Row { std::string key; std::string val; bool mono; bool danger; bool accent_val; };
    std::vector<Row> rows = {
        {s.set_computer_status, pc_summary, false, false, snap_.device_bridge_connected},
        {s.set_auto_computer, cfg.auto_allow_computer ? s.val_on : s.val_off, false, false, cfg.auto_allow_computer},
        {s.set_camera_skill, skill_summary, false, false, skill_accent},
        {s.set_stream_replies, cfg.stream_replies ? s.val_on : s.val_off, false, false, cfg.stream_replies},
        {s.set_show_tools, cfg.show_tool_activity ? s.val_on : s.val_off, false, false, cfg.show_tool_activity},
        {s.set_load_images, cfg.load_remote_images ? s.val_on : s.val_off, false, false, cfg.load_remote_images},
        {s.set_voice_status, voice_summary, true, false, false},
        {s.set_auto_speak, cfg.auto_speak ? s.val_on : s.val_off, false, false, cfg.auto_speak},
        {s.set_vad_auto_stop, cfg.voice_vad_auto_stop ? s.val_on : s.val_off, false, false, cfg.voice_vad_auto_stop},
        {s.set_voice_continuous, cfg.voice_continuous ? s.val_on : s.val_off, false, false, cfg.voice_continuous},
        {s.set_mic_source, cfg.mic_source == "DMIC" ? "DMIC" : "AMIC", true, false, false},
        {s.set_language, language_display_name(cfg.language, ui_lang_), false, false, false},
        {s.set_auto_read, cfg.auto_mark_read ? s.val_on : s.val_off, false, false, false},
        {s.set_server, cfg.server_url.empty() ? "-" : cfg.server_url, true, false, false},
        {s.set_account, !snap_.me.email.empty() ? snap_.me.email : (cfg.email.empty() ? "-" : cfg.email), false, false, false},
        {s.set_reconnect, "", false, false, false},
        {s.set_edit_login, "", false, false, false},
        {s.set_sign_out, "", false, true, false},
    };
    if (settings_index_ >= static_cast<int>(rows.size())) settings_index_ = static_cast<int>(rows.size()) - 1;

    lv_obj_t *focus = nullptr;
    for (int i = 0; i < static_cast<int>(rows.size()); ++i) {
        bool sel = (i == settings_index_);
        lv_obj_t *card = lv_obj_create(list);
        reset_box_style(card);
        lv_obj_set_size(card, kScreenW - 12, 27);
        lv_obj_set_style_bg_color(card, lv_color_hex(sel ? kColCardFocus : kColSurface), 0);
        lv_obj_set_style_bg_opa(card, LV_OPA_COVER, 0);
        lv_obj_set_style_border_width(card, 1, 0);
        lv_obj_set_style_border_color(card, lv_color_hex(sel ? (rows[i].danger ? kColErr : kColAccent) : kColBorder), 0);
        lv_obj_set_style_radius(card, 4, 0);
        lv_obj_remove_flag(card, LV_OBJ_FLAG_SCROLLABLE);

        lv_obj_t *kl = lv_label_create(card);
        lv_obj_align(kl, LV_ALIGN_LEFT_MID, 6, 0);
        lv_obj_set_style_text_font(kl, font_body(), 0);
        lv_obj_set_style_text_color(kl, lv_color_hex(rows[i].danger ? kColErr : kColText), 0);
        lv_label_set_text(kl, rows[i].key.c_str());

        if (!rows[i].val.empty()) {
            lv_obj_t *vl = lv_label_create(card);
            lv_obj_set_size(vl, 155, 19);
            lv_obj_align(vl, LV_ALIGN_RIGHT_MID, -6, 0);
            lv_label_set_long_mode(vl, LV_LABEL_LONG_DOT);
            lv_obj_set_style_text_align(vl, LV_TEXT_ALIGN_RIGHT, 0);
            lv_obj_set_style_text_font(vl, rows[i].mono ? font_mono() : font_quick(), 0);
            lv_obj_set_style_text_color(vl, lv_color_hex(rows[i].accent_val ? kColOk : kColMuted), 0);
            lv_label_set_text(vl, rows[i].val.c_str());
        }
        if (sel) focus = card;
    }
    if (focus) lv_obj_scroll_to_view(focus, LV_ANIM_OFF);

    QuickAction slots[5];
    slots[0] = {s.qa_back, false, true};
    slots[1] = {s.qa_refresh, false, true};
    build_quick_bar(root, slots);
}

void RakazoApp::handle_textarea_key(lv_obj_t *ta, const struct key_item &item, bool multiline) {
    if (!ta) return;
    if (item.key_code == KEY_BACKSPACE || item.codepoint == LV_KEY_BACKSPACE) {
        lv_textarea_delete_char(ta);
        return;
    }
    if (item.key_code == KEY_DELETE || item.codepoint == LV_KEY_DEL) {
        lv_textarea_delete_char_forward(ta);
        return;
    }
    if (item.key_code == KEY_LEFT) {
        lv_textarea_cursor_left(ta);
        return;
    }
    if (item.key_code == KEY_RIGHT) {
        lv_textarea_cursor_right(ta);
        return;
    }
    if (multiline && item.key_code == KEY_UP) {
        lv_textarea_cursor_up(ta);
        return;
    }
    if (multiline && item.key_code == KEY_DOWN) {
        lv_textarea_cursor_down(ta);
        return;
    }
    if (item.key_code == KEY_HOME) {
        lv_textarea_set_cursor_pos(ta, 0);
        return;
    }
    if (item.key_code == KEY_END) {
        lv_textarea_set_cursor_pos(ta, LV_TEXTAREA_CURSOR_LAST);
        return;
    }
#if LV_USE_SDL
    if ((item.mods & (KBD_MOD_CTRL | KBD_MOD_LOGO)) &&
        (item.utf8[0] == 'v' || item.utf8[0] == 'V')) {
        if (SDL_HasClipboardText()) {
            char *clip = SDL_GetClipboardText();
            if (clip) {
                lv_textarea_add_text(ta, clip);
                SDL_free(clip);
            }
        }
        return;
    }
#endif
    if (multiline && is_enter_key(item) && (item.mods & KBD_MOD_SHIFT)) {
        lv_textarea_add_char(ta, '\n');
        return;
    }
    if (is_printable_utf8(item) && !(item.mods & (KBD_MOD_CTRL | KBD_MOD_ALT | KBD_MOD_LOGO))) {
        lv_textarea_add_text(ta, item.utf8);
    }
}

void RakazoApp::handle_key(const struct key_item &item) {
    // Esc short vs long press handling across all screens
    if (item.key_code == KEY_ESC || item.codepoint == LV_KEY_ESC) {
        if (item.key_state == KBD_KEY_PRESSED) {
            if (!esc_down_) {
                esc_down_ = true;
                esc_down_ms_ = now_ms();
                esc_long_fired_ = false;
            }
            return;
        }
        if (item.key_state == KBD_KEY_REPEATED) {
            if (esc_down_ && !esc_long_fired_ && (now_ms() - esc_down_ms_) >= kLongEscMs) {
                esc_long_fired_ = true;
                quit_requested_ = true;
                LVGL_RUN_FLAGE = 0;
            }
            return;
        }
        if (item.key_state == KBD_KEY_RELEASED) {
            bool was_long = esc_long_fired_;
            esc_down_ = false;
            esc_long_fired_ = false;
            if (was_long) return;
            // Short Esc cancels active voice recording or playback first, otherwise goes one level back
            if (snap_.voice_recording) {
                client_.cancel_voice_recording();
                return;
            }
            if ((snap_.voice_speaking || snap_.voice_preparing) && screen_ == Screen::Chat) {
                client_.stop_speaking();
                return;
            }
            switch (screen_) {
            case Screen::Compose:
                if (compose_ta_) compose_draft_ = lv_textarea_get_text(compose_ta_);
                switch_screen(Screen::Chat);
                break;
            case Screen::ApprovalModal:
                switch_screen(Screen::Chat);
                break;
            case Screen::Chat:
                switch_screen(Screen::Roster);
                break;
            case Screen::Approvals:
            case Screen::Spaces:
            case Screen::Settings:
                switch_screen(Screen::Roster);
                break;
            case Screen::Routines:
                switch_screen(routines_return_screen_);
                break;
            case Screen::Login:
                if (login_return_screen_ != Screen::Login && snap_.phase == ConnectionPhase::Ready) {
                    switch_screen(login_return_screen_);
                } else {
                    show_toast(ui_strings(ui_lang_).hint_hold_esc, false, 2000);
                }
                break;
            case Screen::Roster:
                show_toast(ui_strings(ui_lang_).hint_hold_esc, false, 2000);
                break;
            }
            return;
        }
    }

    if (item.key_state == KBD_KEY_RELEASED) return;

    switch (screen_) {
    case Screen::Login:         handle_login_key(item); break;
    case Screen::Roster:        handle_roster_key(item); break;
    case Screen::Chat:          handle_chat_key(item); break;
    case Screen::Compose:       handle_compose_key(item); break;
    case Screen::ApprovalModal: handle_approval_modal_key(item); break;
    case Screen::Approvals:     handle_approvals_key(item); break;
    case Screen::Spaces:        handle_spaces_key(item); break;
    case Screen::Routines:      handle_routines_key(item); break;
    case Screen::Settings:      handle_settings_key(item); break;
    }
}

void RakazoApp::handle_login_key(const struct key_item &item) {
    auto save_fields = [&]() {
        if (login_ta_server_) login_server_ = lv_textarea_get_text(login_ta_server_);
        if (login_ta_email_)  login_email_  = lv_textarea_get_text(login_ta_email_);
        if (login_ta_secret_) {
            if (login_otp_mode_) login_otp_ = lv_textarea_get_text(login_ta_secret_);
            else login_password_ = lv_textarea_get_text(login_ta_secret_);
        }
    };

    // Only hardware arrows and Tab move focus; never steal printable letters F/Z/X/C or 4/5/6/7/8!
    if (item.key_code == KEY_UP) {
        save_fields();
        login_focus_ = (login_focus_ + 5) % 6;
        rebuild_screen();
        return;
    }
    if (item.key_code == KEY_DOWN || item.key_code == KEY_TAB) {
        save_fields();
        login_focus_ = (login_focus_ + 1) % 6;
        rebuild_screen();
        return;
    }

    if (login_focus_ == 1) {
        if (is_enter_key(item) || item.key_code == KEY_LEFT || item.key_code == KEY_RIGHT ||
            item.key_code == KEY_SPACE) {
            save_fields();
            login_otp_mode_ = !login_otp_mode_;
            rebuild_screen();
        }
        return;
    }

    if (login_focus_ == 4 || login_focus_ == 5) {
        if (item.key_code == KEY_LEFT || item.key_code == KEY_RIGHT) {
            save_fields();
            login_focus_ = (login_focus_ == 4) ? 5 : 4;
            rebuild_screen();
            return;
        }
        if (is_enter_key(item) || item.key_code == KEY_SPACE) {
            save_fields();
            if (login_focus_ == 4) {
                if (login_otp_mode_) client_.request_email_otp(login_server_, login_email_);
                else client_.test_server(login_server_);
            } else {
                if (login_otp_mode_) client_.sign_in_email_otp(login_server_, login_email_, login_otp_);
                else client_.sign_in_password(login_server_, login_email_, login_password_);
            }
            return;
        }
        return;
    }

    // Active text field: 0=server, 2=email, 3=password/otp
    if (is_enter_key(item)) {
        save_fields();
        if (login_focus_ == 0) {
            login_focus_ = 2;
            rebuild_screen();
        } else if (login_focus_ == 2) {
            login_focus_ = 3;
            rebuild_screen();
        } else if (login_focus_ == 3) {
            if (login_otp_mode_) client_.sign_in_email_otp(login_server_, login_email_, login_otp_);
            else client_.sign_in_password(login_server_, login_email_, login_password_);
        }
        return;
    }

    lv_obj_t *ta = (login_focus_ == 0) ? login_ta_server_
                 : (login_focus_ == 2) ? login_ta_email_
                                       : login_ta_secret_;
    handle_textarea_key(ta, item, false);
    save_fields();
}

void RakazoApp::handle_roster_key(const struct key_item &item) {
    auto chats = visible_chats_for_active_space();
    int count = static_cast<int>(chats.size());

    if (is_nav_up(item) && count > 0) {
        roster_index_ = (roster_index_ - 1 + count) % count;
        rebuild_screen();
        return;
    }
    if (is_nav_down(item) && count > 0) {
        roster_index_ = (roster_index_ + 1) % count;
        rebuild_screen();
        return;
    }
    if ((is_nav_left(item) || is_nav_right(item)) && snap_.spaces.size() > 1) {
        int cur = 0;
        for (int i = 0; i < static_cast<int>(snap_.spaces.size()); ++i) {
            if (snap_.spaces[static_cast<size_t>(i)].id == snap_.active_space_id) { cur = i; break; }
        }
        int delta = is_nav_left(item) ? -1 : 1;
        int next = (cur + delta + static_cast<int>(snap_.spaces.size())) % static_cast<int>(snap_.spaces.size());
        roster_index_ = 0;
        client_.select_space(snap_.spaces[static_cast<size_t>(next)].id);
        return;
    }
    if ((is_enter_key(item) || item.key_code == KEY_SPACE) && count > 0) {
        const ChatItem &c = chats[static_cast<size_t>(roster_index_)];
        chat_stick_bottom_ = true;
        chat_saved_scroll_y_ = 0;
        client_.open_chat(c.space_id, c.id, c.is_group);
        switch_screen(Screen::Chat);
        return;
    }

    int slot = quick_slot_for_key(item);
    if (slot == 0) {
        spaces_index_ = 0;
        for (int i = 0; i < static_cast<int>(snap_.spaces.size()); ++i) {
            if (snap_.spaces[static_cast<size_t>(i)].id == snap_.active_space_id) { spaces_index_ = i; break; }
        }
        switch_screen(Screen::Spaces);
    } else if (slot == 1) {
        client_.refresh_roster();
    } else if (slot == 2) {
        approvals_index_ = 0;
        switch_screen(Screen::Approvals);
    } else if (slot == 3) {
        settings_index_ = 0;
        switch_screen(Screen::Settings);
    } else if (slot == 4 && count > 0) {
        const ChatItem &c = chats[static_cast<size_t>(roster_index_)];
        if (!c.is_group) {
            routines_return_screen_ = Screen::Roster;
            routines_index_ = 0;
            client_.load_routines(c.id);
            switch_screen(Screen::Routines);
        }
    }
}

void RakazoApp::handle_chat_key(const struct key_item &item) {
    const ThreadView &tv = snap_.thread;
    int slot = quick_slot_for_key(item);

    // Voice recording mode shortcuts
    if (snap_.voice_recording) {
        if (is_enter_key(item) || item.key_code == KEY_SPACE || item.key_code == KEY_V || slot == 2) {
            client_.finish_voice_recording(true);
            return;
        }
        if (item.key_code == KEY_E || slot == 1) {
            client_.finish_voice_recording(false);
            return;
        }
        if (slot == 0) {
            client_.cancel_voice_recording();
            return;
        }
        return;
    }

    auto scroll_by = [&](int32_t dy) {
        if (!chat_scroll_) return;
        lv_obj_scroll_by_bounded(chat_scroll_, 0, -dy, LV_ANIM_OFF);
        chat_saved_scroll_y_ = lv_obj_get_scroll_y(chat_scroll_);
        chat_stick_bottom_ = (lv_obj_get_scroll_bottom(chat_scroll_) <= 6);
    };

    if (is_nav_up(item)) { scroll_by(-36); return; }
    if (is_nav_down(item)) { scroll_by(36); return; }
    if (item.key_code == KEY_PAGEUP) { scroll_by(-96); return; }
    if (item.key_code == KEY_PAGEDOWN) { scroll_by(96); return; }
    if (is_nav_left(item) || is_nav_right(item)) {
        auto chats = visible_chats_for_active_space();
        int count = static_cast<int>(chats.size());
        if (count > 1) {
            int cur = (roster_index_ >= 0 && roster_index_ < count) ? roster_index_ : 0;
            for (int i = 0; i < count; ++i) {
                if (chats[static_cast<size_t>(i)].id == tv.chat_id &&
                    chats[static_cast<size_t>(i)].is_group == tv.is_group) {
                    cur = i;
                    break;
                }
            }
            int delta = is_nav_left(item) ? -1 : 1;
            int next = (cur + delta + count) % count;
            roster_index_ = next;
            const ChatItem &target = chats[static_cast<size_t>(next)];
            client_.stop_speaking();
            chat_stick_bottom_ = true;
            chat_saved_scroll_y_ = 0;
            client_.open_chat(target.space_id, target.id, target.is_group);
        }
        return;
    }

    const AskPrompt *pending_ask = find_pending_ask(tv);
    auto open_compose_or_ask = [&]() {
        if (pending_ask && !pending_ask->actions.empty()) {
            active_ask_ = *pending_ask;
            approval_action_index_ = 0;
            switch_screen(Screen::ApprovalModal);
        } else {
            if (compose_draft_chat_id_ != tv.chat_id) {
                compose_draft_.clear();
                compose_draft_chat_id_ = tv.chat_id;
            }
            switch_screen(Screen::Compose);
        }
    };

    if (is_enter_key(item)) {
        open_compose_or_ask();
        return;
    }
    if (item.key_code == KEY_V || item.key_code == KEY_SPACE) {
        client_.start_voice_recording();
        return;
    }
    if (item.key_code == KEY_P) {
        client_.speak_latest_bot_reply();
        return;
    }
    if (item.key_code == KEY_O && tv.older_cursor >= 0) {
        chat_stick_bottom_ = false;
        client_.load_older_messages();
        return;
    }
    if (item.key_code == KEY_R && !tv.is_group && !tv.chat_id.empty()) {
        routines_return_screen_ = Screen::Chat;
        routines_index_ = 0;
        client_.load_routines(tv.chat_id);
        switch_screen(Screen::Routines);
        return;
    }

    bool stt_available = !snap_.voice.checked || snap_.voice.transcribe;
    bool tts_available = !snap_.voice.checked || snap_.voice.ready;
    bool is_tts_busy = snap_.voice_speaking || snap_.voice_preparing;

    if (slot == 0) {
        switch_screen(Screen::Roster);
    } else if (slot == 1) {
        if (stt_available) {
            client_.start_voice_recording();
        } else if (tv.older_cursor >= 0) {
            chat_stick_bottom_ = false;
            client_.load_older_messages();
        }
    } else if (slot == 2) {
        open_compose_or_ask();
    } else if (slot == 3) {
        if (tv.is_running()) {
            client_.stop_run();
        } else if (snap_.pending_send_failed) {
            client_.retry_pending_send();
        } else if (tv.is_failed() && tv.run_retryable && !tv.run_id.empty()) {
            client_.retry_run();
        } else if (tv.older_cursor >= 0) {
            chat_stick_bottom_ = false;
            client_.load_older_messages();
        } else {
            client_.refresh_thread();
        }
    } else if (slot == 4) {
        if (is_tts_busy) {
            client_.stop_speaking();
        } else if (tts_available) {
            client_.speak_latest_bot_reply();
        } else if (!tv.is_group && !tv.chat_id.empty()) {
            routines_return_screen_ = Screen::Chat;
            routines_index_ = 0;
            client_.load_routines(tv.chat_id);
            switch_screen(Screen::Routines);
        }
    }
}

void RakazoApp::handle_compose_key(const struct key_item &item) {
    if (!compose_ta_) return;
    if (item.key_code == KEY_TAB) {
        compose_draft_ = lv_textarea_get_text(compose_ta_);
        if (snap_.voice_recording) {
            client_.finish_voice_recording(false);
        } else {
            client_.start_voice_recording();
        }
        return;
    }
    if (snap_.voice_recording) {
        if (is_enter_key(item)) {
            client_.finish_voice_recording(false);
        }
        return;
    }
    if (is_enter_key(item) && !(item.mods & KBD_MOD_SHIFT)) {
        std::string text = lv_textarea_get_text(compose_ta_);
        bool has_visible = false;
        for (unsigned char ch : text) {
            if (!std::isspace(ch)) { has_visible = true; break; }
        }
        if (has_visible) {
            compose_draft_.clear();
            chat_stick_bottom_ = true;
            client_.send_message(text);
            switch_screen(Screen::Chat);
        }
        return;
    }
    handle_textarea_key(compose_ta_, item, true);
    compose_draft_ = lv_textarea_get_text(compose_ta_);
}

void RakazoApp::handle_approval_modal_key(const struct key_item &item) {
    int count = static_cast<int>(active_ask_.actions.size());
    if ((is_nav_left(item) || is_nav_up(item)) && count > 0) {
        approval_action_index_ = (approval_action_index_ - 1 + count) % count;
        rebuild_screen();
        return;
    }
    if ((is_nav_right(item) || is_nav_down(item)) && count > 0) {
        approval_action_index_ = (approval_action_index_ + 1) % count;
        rebuild_screen();
        return;
    }
    int slot = quick_slot_for_key(item);
    if (slot == 0) {
        switch_screen(Screen::Chat);
        return;
    }
    if ((is_enter_key(item) || item.key_code == KEY_SPACE || slot == 2) && count > 0) {
        const auto &act = active_ask_.actions[static_cast<size_t>(approval_action_index_)];
        client_.answer_ask(active_ask_, act.id);
        switch_screen(Screen::Chat);
    }
}

void RakazoApp::handle_approvals_key(const struct key_item &item) {
    int count = static_cast<int>(snap_.waiting_runs.size());
    if (is_nav_up(item) && count > 0) {
        approvals_index_ = (approvals_index_ - 1 + count) % count;
        rebuild_screen();
        return;
    }
    if (is_nav_down(item) && count > 0) {
        approvals_index_ = (approvals_index_ + 1) % count;
        rebuild_screen();
        return;
    }
    int slot = quick_slot_for_key(item);
    if (slot == 0) {
        switch_screen(Screen::Roster);
    } else if (slot == 1) {
        client_.refresh_roster();
    } else if ((is_enter_key(item) || slot == 2) && count > 0) {
        const auto &r = snap_.waiting_runs[static_cast<size_t>(approvals_index_)];
        bool is_group = !r.group_id.empty();
        std::string cid = is_group ? r.group_id : r.bot_id;
        chat_stick_bottom_ = true;
        client_.open_chat(snap_.active_space_id, cid, is_group);
        switch_screen(Screen::Chat);
    }
}

void RakazoApp::handle_spaces_key(const struct key_item &item) {
    int count = static_cast<int>(snap_.spaces.size());
    if (is_nav_up(item) && count > 0) {
        spaces_index_ = (spaces_index_ - 1 + count) % count;
        rebuild_screen();
        return;
    }
    if (is_nav_down(item) && count > 0) {
        spaces_index_ = (spaces_index_ + 1) % count;
        rebuild_screen();
        return;
    }
    int slot = quick_slot_for_key(item);
    if (slot == 0) {
        switch_screen(Screen::Roster);
    } else if (slot == 1) {
        client_.refresh_roster();
    } else if (is_enter_key(item) && count > 0) {
        roster_index_ = 0;
        client_.select_space(snap_.spaces[static_cast<size_t>(spaces_index_)].id);
        switch_screen(Screen::Roster);
    }
}

void RakazoApp::handle_routines_key(const struct key_item &item) {
    int count = static_cast<int>(snap_.routines.size());
    if (is_nav_up(item) && count > 0) {
        routines_index_ = (routines_index_ - 1 + count) % count;
        rebuild_screen();
        return;
    }
    if (is_nav_down(item) && count > 0) {
        routines_index_ = (routines_index_ + 1) % count;
        rebuild_screen();
        return;
    }
    int slot = quick_slot_for_key(item);
    if (slot == 0) {
        switch_screen(routines_return_screen_);
    } else if (slot == 1 && !snap_.routines_bot_id.empty()) {
        client_.load_routines(snap_.routines_bot_id);
    } else if ((is_enter_key(item) || slot == 2) && count > 0) {
        const auto &r = snap_.routines[static_cast<size_t>(routines_index_)];
        client_.toggle_routine(r.id, !r.active);
    } else if (slot == 3 && count > 0) {
        const auto &r = snap_.routines[static_cast<size_t>(routines_index_)];
        client_.trigger_routine(r.id);
        show_toast("Started: " + r.name, false, 2200);
    }
}

void RakazoApp::handle_settings_key(const struct key_item &item) {
    constexpr int kCount = 18;
    if (is_nav_up(item)) {
        settings_index_ = (settings_index_ - 1 + kCount) % kCount;
        rebuild_screen();
        return;
    }
    if (is_nav_down(item)) {
        settings_index_ = (settings_index_ + 1) % kCount;
        rebuild_screen();
        return;
    }
    int slot = quick_slot_for_key(item);
    if (slot == 0) {
        switch_screen(Screen::Roster);
        return;
    }
    if (slot == 1) {
        client_.refresh_roster();
        return;
    }
    if (is_enter_key(item) || is_nav_left(item) || is_nav_right(item)) {
        ClientConfig cfg = client_.config();
        if (settings_index_ == 0 && is_enter_key(item)) {
            client_.reconnect_device_bridge();
            show_toast(ui_strings(ui_lang_).pc_pairing, false, 2000);
        } else if (settings_index_ == 1) {
            client_.set_auto_allow_computer(!cfg.auto_allow_computer);
            rebuild_screen();
        } else if (settings_index_ == 2) {
            if (is_enter_key(item)) {
                if (!cfg.sync_camera_skill) client_.set_sync_camera_skill(true);
                else client_.sync_camera_skill_now(true);
                show_toast(ui_strings(ui_lang_).skill_syncing, false, 2000);
            } else {
                client_.set_sync_camera_skill(!cfg.sync_camera_skill);
            }
            rebuild_screen();
        } else if (settings_index_ == 3) {
            client_.set_stream_replies(!cfg.stream_replies);
            rebuild_screen();
        } else if (settings_index_ == 4) {
            client_.set_show_tool_activity(!cfg.show_tool_activity);
            rebuild_screen();
        } else if (settings_index_ == 5) {
            client_.set_load_remote_images(!cfg.load_remote_images);
            rebuild_screen();
        } else if (settings_index_ == 7) {
            client_.set_auto_speak(!cfg.auto_speak);
            rebuild_screen();
        } else if (settings_index_ == 8) {
            client_.set_voice_vad_auto_stop(!cfg.voice_vad_auto_stop);
            rebuild_screen();
        } else if (settings_index_ == 9) {
            client_.set_voice_continuous(!cfg.voice_continuous);
            rebuild_screen();
        } else if (settings_index_ == 10) {
            client_.set_mic_source(cfg.mic_source == "DMIC" ? "AMIC" : "DMIC");
            rebuild_screen();
        } else if (settings_index_ == 11) {
            static const char *kLangs[] = {"auto", "zh-CN", "en", "ja"};
            int idx = 0;
            for (int i = 0; i < 4; ++i) {
                if (cfg.language == kLangs[i]) { idx = i; break; }
            }
            int delta = is_nav_left(item) ? -1 : 1;
            int next = (idx + delta + 4) % 4;
            client_.set_language(kLangs[next]);
            ui_lang_ = resolve_language(kLangs[next]);
            rebuild_fonts_for_lang(ui_lang_);
            rebuild_screen();
        } else if (settings_index_ == 12) {
            client_.set_auto_mark_read(!cfg.auto_mark_read);
            rebuild_screen();
        } else if (is_enter_key(item) && settings_index_ == 15) {
            client_.connect_saved();
            switch_screen(Screen::Roster);
        } else if (is_enter_key(item) && settings_index_ == 16) {
            login_server_ = cfg.server_url;
            login_email_ = cfg.email;
            login_password_.clear();
            login_otp_.clear();
            login_focus_ = 0;
            login_return_screen_ = Screen::Settings;
            auto_opened_roster_ = true;
            switch_screen(Screen::Login);
        } else if (is_enter_key(item) && settings_index_ == 17) {
            auto_opened_roster_ = false;
            client_.sign_out();
            switch_screen(Screen::Login);
        }
    }
}

namespace {

inline uint16_t pack_rgb565(uint8_t r, uint8_t g, uint8_t b) {
    return static_cast<uint16_t>(((r & 0xF8u) << 8) | ((g & 0xFCu) << 3) | (b >> 3));
}

bool decode_via_ffmpeg_ppm(const std::string &raw,
                           uint32_t max_w,
                           uint32_t max_h,
                           std::vector<uint8_t> &out_rgb565,
                           uint32_t &out_w,
                           uint32_t &out_h) {
    int in_p[2] = {-1, -1};
    int out_p[2] = {-1, -1};
    if (pipe(in_p) != 0 || pipe(out_p) != 0) {
        if (in_p[0] >= 0) { close(in_p[0]); close(in_p[1]); }
        if (out_p[0] >= 0) { close(out_p[0]); close(out_p[1]); }
        return false;
    }
    char vf[96];
    std::snprintf(vf, sizeof(vf), "scale='min(%u,iw)':'min(%u,ih)':force_original_aspect_ratio=decrease", max_w, max_h);

    pid_t pid = fork();
    if (pid == 0) {
        dup2(in_p[0], STDIN_FILENO);
        dup2(out_p[1], STDOUT_FILENO);
        int devnull = open("/dev/null", O_WRONLY);
        if (devnull >= 0) { dup2(devnull, STDERR_FILENO); close(devnull); }
        close(in_p[0]); close(in_p[1]);
        close(out_p[0]); close(out_p[1]);
        execlp("ffmpeg", "ffmpeg", "-v", "error", "-i", "pipe:0",
               "-vf", vf, "-vframes", "1", "-f", "image2pipe", "-vcodec", "ppm", "pipe:1", nullptr);
        _exit(127);
    }
    close(in_p[0]);
    close(out_p[1]);
    if (pid < 0) {
        close(in_p[1]);
        close(out_p[0]);
        return false;
    }

    fcntl(in_p[1], F_SETFL, O_NONBLOCK);
    fcntl(out_p[0], F_SETFL, O_NONBLOCK);
    size_t woff = 0;
    bool in_open = true, out_open = true;
    std::string ppm;
    ppm.reserve(max_w * max_h * 3u + 64u);
    auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(4);

    while ((in_open || out_open) && std::chrono::steady_clock::now() < deadline) {
        struct pollfd pfds[2];
        int nfds = 0;
        if (in_open) pfds[nfds++] = {in_p[1], POLLOUT, 0};
        if (out_open) pfds[nfds++] = {out_p[0], POLLIN, 0};
        if (poll(pfds, nfds, 100) <= 0) continue;
        for (int i = 0; i < nfds; ++i) {
            if (in_open && pfds[i].fd == in_p[1]) {
                if (pfds[i].revents & (POLLERR | POLLHUP)) {
                    close(in_p[1]); in_open = false;
                } else if (pfds[i].revents & POLLOUT) {
                    ssize_t w = write(in_p[1], raw.data() + woff, raw.size() - woff);
                    if (w > 0) {
                        woff += static_cast<size_t>(w);
                        if (woff >= raw.size()) { close(in_p[1]); in_open = false; }
                    } else if (w < 0 && errno != EAGAIN && errno != EWOULDBLOCK) {
                        close(in_p[1]); in_open = false;
                    }
                }
            } else if (out_open && pfds[i].fd == out_p[0]) {
                char buf[4096];
                ssize_t r = read(out_p[0], buf, sizeof(buf));
                if (r > 0) {
                    if (ppm.size() + static_cast<size_t>(r) <= 512u * 1024u) {
                        ppm.append(buf, static_cast<size_t>(r));
                    } else {
                        close(out_p[0]); out_open = false;
                    }
                } else if (r == 0 || (r < 0 && errno != EAGAIN && errno != EWOULDBLOCK)) {
                    close(out_p[0]); out_open = false;
                }
            }
        }
    }
    if (in_open) close(in_p[1]);
    if (out_open) close(out_p[0]);
    int st = 0;
    if (waitpid(pid, &st, WNOHANG) == 0) {
        kill(pid, SIGKILL);
        waitpid(pid, &st, 0);
    }

    // Parse binary PPM P6 header
    if (ppm.size() < 12 || ppm[0] != 'P' || ppm[1] != '6') return false;
    size_t pos = 2;
    auto next_tok = [&]() -> std::string {
        while (pos < ppm.size()) {
            if (ppm[pos] == '#') {
                while (pos < ppm.size() && ppm[pos] != '\n') ++pos;
            } else if (std::isspace(static_cast<unsigned char>(ppm[pos]))) {
                ++pos;
            } else {
                break;
            }
        }
        size_t s = pos;
        while (pos < ppm.size() && !std::isspace(static_cast<unsigned char>(ppm[pos]))) ++pos;
        return ppm.substr(s, pos - s);
    };
    unsigned w = static_cast<unsigned>(std::strtoul(next_tok().c_str(), nullptr, 10));
    unsigned h = static_cast<unsigned>(std::strtoul(next_tok().c_str(), nullptr, 10));
    unsigned maxv = static_cast<unsigned>(std::strtoul(next_tok().c_str(), nullptr, 10));
    if (w == 0 || h == 0 || w > max_w || h > max_h || maxv != 255 || pos >= ppm.size()) return false;
    ++pos;  // single whitespace byte after maxval
    size_t need = static_cast<size_t>(w) * h * 3u;
    if (ppm.size() - pos < need) return false;

    out_w = w;
    out_h = h;
    out_rgb565.resize(static_cast<size_t>(w) * h * 2u);
    const uint8_t *src = reinterpret_cast<const uint8_t *>(ppm.data() + pos);
    for (size_t i = 0; i < static_cast<size_t>(w) * h; ++i) {
        uint16_t px = pack_rgb565(src[i * 3u], src[i * 3u + 1u], src[i * 3u + 2u]);
        out_rgb565[i * 2u] = static_cast<uint8_t>(px & 0xFFu);
        out_rgb565[i * 2u + 1u] = static_cast<uint8_t>((px >> 8) & 0xFFu);
    }
    return true;
}

}  // namespace

std::shared_ptr<RakazoApp::DecodedImage> RakazoApp::decode_or_get_image(
    const std::string &key, const std::string &raw_bytes) {
    auto it = decoded_images_.find(key);
    if (it != decoded_images_.end() && it->second && it->second->source_size == raw_bytes.size()) {
        return it->second;
    }

    constexpr uint32_t kMaxImgW = 280;
    constexpr uint32_t kMaxImgH = 96;
    auto img = std::make_shared<DecodedImage>();
    img->source_size = raw_bytes.size();

    bool ok = false;
#if LV_USE_LODEPNG
    if (raw_bytes.size() >= 8 &&
        static_cast<uint8_t>(raw_bytes[0]) == 0x89u && raw_bytes[1] == 'P' &&
        raw_bytes[2] == 'N' && raw_bytes[3] == 'G') {
        // LVGL 9.5's bundled lodepng returns an lv_draw_buf_t* via the out pointer!
        lv_draw_buf_t *decoded_buf = nullptr;
        unsigned sw = 0, sh = 0;
        if (lodepng_decode32(reinterpret_cast<unsigned char **>(&decoded_buf), &sw, &sh,
                             reinterpret_cast<const unsigned char *>(raw_bytes.data()),
                             raw_bytes.size()) == 0 &&
            decoded_buf && decoded_buf->data && sw > 0 && sh > 0) {
            uint32_t dw = sw, dh = sh;
            if (dw > kMaxImgW || dh > kMaxImgH) {
                double sx = static_cast<double>(kMaxImgW) / static_cast<double>(dw);
                double sy = static_cast<double>(kMaxImgH) / static_cast<double>(dh);
                double sc = std::min(sx, sy);
                dw = std::max<uint32_t>(1u, static_cast<uint32_t>(dw * sc));
                dh = std::max<uint32_t>(1u, static_cast<uint32_t>(dh * sc));
            }
            const uint8_t *rgba = decoded_buf->data;
            const size_t row_stride = decoded_buf->header.stride
                                          ? static_cast<size_t>(decoded_buf->header.stride)
                                          : static_cast<size_t>(sw) * 4u;
            img->width = dw;
            img->height = dh;
            img->pixels.resize(static_cast<size_t>(dw) * dh * 2u);
            for (uint32_t y = 0; y < dh; ++y) {
                uint32_t sy_i = std::min<uint32_t>(sh - 1u, (y * sh) / dh);
                const uint8_t *row = rgba + static_cast<size_t>(sy_i) * row_stride;
                for (uint32_t x = 0; x < dw; ++x) {
                    uint32_t sx_i = std::min<uint32_t>(sw - 1u, (x * sw) / dw);
                    const uint8_t *p = row + static_cast<size_t>(sx_i) * 4u;
                    uint8_t a = p[3];
                    uint8_t r = static_cast<uint8_t>((p[0] * a + 0x20u * (255u - a)) / 255u);
                    uint8_t g = static_cast<uint8_t>((p[1] * a + 0x20u * (255u - a)) / 255u);
                    uint8_t b = static_cast<uint8_t>((p[2] * a + 0x24u * (255u - a)) / 255u);
                    uint16_t px = pack_rgb565(r, g, b);
                    size_t dst = (static_cast<size_t>(y) * dw + x) * 2u;
                    img->pixels[dst] = static_cast<uint8_t>(px & 0xFFu);
                    img->pixels[dst + 1u] = static_cast<uint8_t>((px >> 8) & 0xFFu);
                }
            }
            lv_draw_buf_destroy(decoded_buf);
            ok = true;
        } else if (decoded_buf) {
            lv_draw_buf_destroy(decoded_buf);
        }
    }
#endif
    if (!ok) {
        ok = decode_via_ffmpeg_ppm(raw_bytes, kMaxImgW, kMaxImgH, img->pixels, img->width, img->height);
    }
    if (!ok || img->width == 0 || img->height == 0 || img->pixels.empty()) {
        return nullptr;
    }

    std::memset(&img->dsc, 0, sizeof(img->dsc));
    img->dsc.header.magic = LV_IMAGE_HEADER_MAGIC;
    img->dsc.header.cf = LV_COLOR_FORMAT_RGB565;
    img->dsc.header.w = img->width;
    img->dsc.header.h = img->height;
    img->dsc.header.stride = img->width * 2u;
    img->dsc.data_size = static_cast<uint32_t>(img->pixels.size());
    img->dsc.data = img->pixels.data();

    decoded_image_lru_.remove(key);
    decoded_image_lru_.push_back(key);
    decoded_images_[key] = img;
    while (decoded_image_lru_.size() > 24u) {
        decoded_images_.erase(decoded_image_lru_.front());
        decoded_image_lru_.pop_front();
    }
    return img;
}

void RakazoApp::append_image_widget(lv_obj_t *parent,
                                    const std::string &cache_key,
                                    const std::string &caption,
                                    bool auto_load,
                                    const std::function<void()> &trigger_load) {
    const UiStrings &s = ui_strings(ui_lang_);

    auto render_decoded = [&](const std::shared_ptr<DecodedImage> &decoded) {
        screen_images_.push_back(decoded);
        lv_obj_t *img = lv_image_create(parent);
        lv_image_set_src(img, &decoded->dsc);
        lv_obj_set_size(img, static_cast<int32_t>(decoded->width), static_cast<int32_t>(decoded->height));
        lv_obj_set_style_radius(img, 3, 0);
        lv_obj_set_style_clip_corner(img, true, 0);
        if (!caption.empty()) {
            lv_obj_t *cl = lv_label_create(parent);
            lv_obj_set_width(cl, kScreenW - 30);
            lv_label_set_long_mode(cl, LV_LABEL_LONG_DOT);
            lv_obj_set_style_text_font(cl, font_mono(), 0);
            lv_obj_set_style_text_color(cl, lv_color_hex(kColMuted), 0);
            lv_label_set_text(cl, truncate_utf8(caption, 42).c_str());
        }
    };

    // Fast path: reuse already-decoded RGB565 thumbnail even if raw bytes were evicted from client cache
    auto dit = decoded_images_.find(cache_key);
    if (dit != decoded_images_.end() && dit->second && !dit->second->pixels.empty()) {
        render_decoded(dit->second);
        return;
    }

    ImageCacheEntry entry;
    bool found = client_.get_cached_image(cache_key, entry);
    if (!found && auto_load) {
        trigger_load();
        found = true;
        entry.status = "loading";
    }

    if (!found) {
        lv_obj_t *pl = lv_label_create(parent);
        lv_obj_set_width(pl, kScreenW - 30);
        lv_label_set_long_mode(pl, LV_LABEL_LONG_DOT);
        lv_obj_set_style_text_font(pl, font_mono(), 0);
        lv_obj_set_style_text_color(pl, lv_color_hex(0x7AB8FF), 0);
        std::string txt = std::string(s.img_disabled) + (caption.empty() ? "" : (" " + caption));
        lv_label_set_text(pl, txt.c_str());
        return;
    }

    if (entry.status == "loading") {
        lv_obj_t *ll = lv_label_create(parent);
        lv_obj_set_width(ll, kScreenW - 30);
        lv_label_set_long_mode(ll, LV_LABEL_LONG_DOT);
        lv_obj_set_style_text_font(ll, font_body(), 0);
        lv_obj_set_style_text_color(ll, lv_color_hex(kColMuted), 0);
        lv_label_set_text(ll, s.img_loading);
        return;
    }

    if (entry.status == "ready" && !entry.bytes.empty()) {
        auto decoded = decode_or_get_image(cache_key, entry.bytes);
        if (decoded) {
            render_decoded(decoded);
            return;
        }
    }

    lv_obj_t *el = lv_label_create(parent);
    lv_obj_set_width(el, kScreenW - 30);
    lv_label_set_long_mode(el, LV_LABEL_LONG_DOT);
    lv_obj_set_style_text_font(el, font_mono(), 0);
    lv_obj_set_style_text_color(el, lv_color_hex(kColMuted), 0);
    std::string err_txt = std::string("[") + s.img_failed +
                          (entry.error.empty() ? "" : (": " + entry.error)) + "]";
    lv_label_set_text(el, err_txt.c_str());
}

namespace {

bool write_rgb24_png(const std::string &path, const unsigned char *rgb, uint32_t w, uint32_t h) {
    auto put_be32 = [](std::vector<unsigned char> &out, uint32_t v) {
        out.push_back(static_cast<unsigned char>((v >> 24) & 0xFF));
        out.push_back(static_cast<unsigned char>((v >> 16) & 0xFF));
        out.push_back(static_cast<unsigned char>((v >> 8) & 0xFF));
        out.push_back(static_cast<unsigned char>(v & 0xFF));
    };
    auto crc32 = [](const unsigned char *data, size_t len) -> uint32_t {
        uint32_t c = 0xFFFFFFFFu;
        for (size_t i = 0; i < len; ++i) {
            c ^= data[i];
            for (int b = 0; b < 8; ++b) {
                c = (c & 1u) ? (0xEDB88320u ^ (c >> 1)) : (c >> 1);
            }
        }
        return c ^ 0xFFFFFFFFu;
    };
    auto append_chunk = [&](std::vector<unsigned char> &png, const char type[4],
                            const unsigned char *data, size_t len) {
        put_be32(png, static_cast<uint32_t>(len));
        size_t start = png.size();
        png.insert(png.end(), type, type + 4);
        if (len > 0) png.insert(png.end(), data, data + len);
        uint32_t crc = crc32(png.data() + start, 4 + len);
        put_be32(png, crc);
    };

    // Build filtered scanlines (filter=0 per row)
    std::vector<unsigned char> raw;
    raw.reserve(static_cast<size_t>(h) * (1u + static_cast<size_t>(w) * 3u));
    for (uint32_t y = 0; y < h; ++y) {
        raw.push_back(0);
        const unsigned char *row = rgb + static_cast<size_t>(y) * w * 3u;
        raw.insert(raw.end(), row, row + static_cast<size_t>(w) * 3u);
    }

    // Wrap raw scanlines in valid uncompressed zlib stream (RFC 1950 + RFC 1951 stored blocks)
    std::vector<unsigned char> zbuf;
    zbuf.push_back(0x78);
    zbuf.push_back(0x01);
    size_t pos = 0;
    while (pos < raw.size()) {
        size_t chunk = std::min<size_t>(65535u, raw.size() - pos);
        bool final_blk = (pos + chunk == raw.size());
        zbuf.push_back(final_blk ? 0x01 : 0x00);
        uint16_t len16 = static_cast<uint16_t>(chunk);
        uint16_t nlen16 = static_cast<uint16_t>(~len16);
        zbuf.push_back(static_cast<unsigned char>(len16 & 0xFF));
        zbuf.push_back(static_cast<unsigned char>((len16 >> 8) & 0xFF));
        zbuf.push_back(static_cast<unsigned char>(nlen16 & 0xFF));
        zbuf.push_back(static_cast<unsigned char>((nlen16 >> 8) & 0xFF));
        zbuf.insert(zbuf.end(), raw.data() + pos, raw.data() + pos + chunk);
        pos += chunk;
    }
    uint32_t s1 = 1, s2 = 0;
    for (unsigned char b : raw) {
        s1 = (s1 + b) % 65521u;
        s2 = (s2 + s1) % 65521u;
    }
    put_be32(zbuf, (s2 << 16) | s1);

    std::vector<unsigned char> png = {0x89, 'P', 'N', 'G', 0x0D, 0x0A, 0x1A, 0x0A};
    std::vector<unsigned char> ihdr;
    put_be32(ihdr, w);
    put_be32(ihdr, h);
    ihdr.push_back(8);  // bit depth
    ihdr.push_back(2);  // color type RGB
    ihdr.push_back(0);  // compression
    ihdr.push_back(0);  // filter
    ihdr.push_back(0);  // interlace
    append_chunk(png, "IHDR", ihdr.data(), ihdr.size());
    append_chunk(png, "IDAT", zbuf.data(), zbuf.size());
    append_chunk(png, "IEND", nullptr, 0);

    std::ofstream ofs(path, std::ios::binary | std::ios::trunc);
    if (!ofs.is_open()) return false;
    ofs.write(reinterpret_cast<const char *>(png.data()), static_cast<std::streamsize>(png.size()));
    return ofs.good();
}

}  // namespace

bool RakazoApp::capture_png(const std::string &path) {
#if LV_USE_SNAPSHOT
    lv_obj_t *scr = lv_screen_active();
    if (!scr) return false;
    lv_refr_now(nullptr);
    lv_draw_buf_t *buf = lv_snapshot_take(scr, LV_COLOR_FORMAT_RGB888);
    if (!buf) return false;

    const uint32_t w = buf->header.w;
    const uint32_t h = buf->header.h;
    const uint32_t stride = buf->header.stride;
    std::vector<unsigned char> rgb(static_cast<size_t>(w) * h * 3u);
    for (uint32_t y = 0; y < h; ++y) {
        const unsigned char *row = buf->data + static_cast<size_t>(y) * stride;
        for (uint32_t x = 0; x < w; ++x) {
            // LVGL RGB888 in memory is B, G, R on little-endian targets
            size_t dst = (static_cast<size_t>(y) * w + x) * 3u;
            rgb[dst + 0] = row[x * 3u + 2u];
            rgb[dst + 1] = row[x * 3u + 1u];
            rgb[dst + 2] = row[x * 3u + 0u];
        }
    }
    lv_draw_buf_destroy(buf);

    return write_rgb24_png(path, rgb.data(), w, h);
#else
    (void)path;
    return false;
#endif
}

}  // namespace rakazo
