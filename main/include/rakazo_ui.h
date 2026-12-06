#pragma once

#include "keyboard_input.h"
#include "rakazo_client.h"
#include "rakazo_i18n.h"
#include "rakazo_types.h"

#include <cstdint>
#include <functional>
#include <list>
#include <map>
#include <memory>
#include <string>
#include <vector>

#include "lvgl/lvgl.h"

namespace rakazo {

enum class Screen {
    Login,
    Roster,
    Chat,
    Compose,
    ApprovalModal,
    Approvals,
    Spaces,
    Routines,
    Settings,
};

class RakazoApp {
public:
    explicit RakazoApp(RakazoClient &client, std::string exe_dir);
    ~RakazoApp();

    void init();
    void tick();
    void handle_key(const struct key_item &item);
    bool quit_requested() const { return quit_requested_; }
    Screen current_screen() const { return screen_; }

    // Capture the active 320x170 LVGL screen directly to an RGB PNG file.
    bool capture_png(const std::string &path);

private:
    struct QuickAction {
        const char *label = nullptr;
        bool primary = false;
        bool active = false;
    };

    void init_fonts();
    void rebuild_fonts_for_lang(UiLang lang);
    const lv_font_t *font_body() const;
    const lv_font_t *font_title() const;
    const lv_font_t *font_quick() const;
    const lv_font_t *font_mono() const;

    void switch_screen(Screen next);
    void rebuild_screen();
    void sync_from_snapshot();
    void show_toast(const std::string &text, bool is_error = false, uint32_t duration_ms = 2800);

    // Header & bottom bars
    void build_header(lv_obj_t *parent,
                      const std::string &title,
                      uint32_t dot_hex,
                      const std::string &badge_text,
                      uint32_t badge_hex);
    void build_quick_bar(lv_obj_t *parent, const QuickAction slots[5]);
    void build_hint_bar(lv_obj_t *parent, const char *hint_text);
    void build_toast_overlay(lv_obj_t *parent);

    // Per-screen builders
    void build_login_screen(lv_obj_t *root);
    void build_roster_screen(lv_obj_t *root);
    void build_chat_screen(lv_obj_t *root);
    void build_compose_screen(lv_obj_t *root);
    void build_approval_modal_screen(lv_obj_t *root);
    void build_approvals_screen(lv_obj_t *root);
    void build_spaces_screen(lv_obj_t *root);
    void build_routines_screen(lv_obj_t *root);
    void build_settings_screen(lv_obj_t *root);

    // Per-screen key handlers
    void handle_login_key(const struct key_item &item);
    void handle_roster_key(const struct key_item &item);
    void handle_chat_key(const struct key_item &item);
    void handle_compose_key(const struct key_item &item);
    void handle_approval_modal_key(const struct key_item &item);
    void handle_approvals_key(const struct key_item &item);
    void handle_spaces_key(const struct key_item &item);
    void handle_routines_key(const struct key_item &item);
    void handle_settings_key(const struct key_item &item);

    // Text editing helpers
    void handle_textarea_key(lv_obj_t *ta, const struct key_item &item, bool multiline);
    std::vector<ChatItem> visible_chats_for_active_space() const;
    std::string active_space_title() const;

    static void screen_key_event_cb(lv_event_t *e);
    static uint64_t now_ms();

    RakazoClient &client_;
    std::string exe_dir_;
    ClientSnapshot snap_;
    uint64_t last_revision_ = 0;
    uint32_t last_thread_content_rev_ = 0;
    uint64_t last_alert_seq_ = 0;
    uint64_t last_voice_transcript_seq_ = 0;
    std::string last_voice_error_;
    int last_rec_seconds_ = -1;
    uint64_t last_voice_ui_ms_ = 0;
    lv_obj_t *voice_bar_label_ = nullptr;

    UiLang ui_lang_ = UiLang::En;
    Screen screen_ = Screen::Login;
    Screen login_return_screen_ = Screen::Login;
    Screen routines_return_screen_ = Screen::Roster;
    bool quit_requested_ = false;
    bool auto_opened_roster_ = false;

    // Esc short vs long press state
    bool esc_down_ = false;
    uint64_t esc_down_ms_ = 0;
    bool esc_long_fired_ = false;

    // Toast state
    std::string toast_text_;
    bool toast_is_error_ = false;
    uint64_t toast_until_ms_ = 0;
    lv_obj_t *toast_box_ = nullptr;
    lv_obj_t *toast_label_ = nullptr;

    // Login form state
    int login_focus_ = 0;  // 0=server, 1=mode, 2=email, 3=secret, 4=btn_left, 5=btn_right
    bool login_otp_mode_ = false;
    std::string login_server_;
    std::string login_email_;
    std::string login_password_;
    std::string login_otp_;
    lv_obj_t *login_ta_server_ = nullptr;
    lv_obj_t *login_ta_email_ = nullptr;
    lv_obj_t *login_ta_secret_ = nullptr;

    // Roster state
    int roster_index_ = 0;
    lv_obj_t *roster_list_ = nullptr;

    // Chat state
    lv_obj_t *chat_scroll_ = nullptr;
    bool chat_stick_bottom_ = true;
    int32_t chat_saved_scroll_y_ = 0;
    std::string compose_draft_;
    std::string compose_draft_chat_id_;
    lv_obj_t *compose_ta_ = nullptr;
    lv_obj_t *compose_count_lbl_ = nullptr;

    // Approval modal state
    AskPrompt active_ask_;
    int approval_action_index_ = 0;

    // Sub-screen list selections
    int approvals_index_ = 0;
    int spaces_index_ = 0;
    int routines_index_ = 0;
    int settings_index_ = 0;

    // Loaded TinyTTF font sets (14px quick/compact, 15px body, 16px title)
    struct FontSet {
        bool attempted = false;
        std::vector<unsigned char> data;
        lv_font_t *f14 = nullptr;
        lv_font_t *f15 = nullptr;
        lv_font_t *f16 = nullptr;
    };
    FontSet font_latin_;
    FontSet font_mono_;
    FontSet font_sc_;
    FontSet font_jp_;

    // Bounded decoded RGB565 image cache for inline chat thumbnails (max 24 images)
    struct DecodedImage {
        std::vector<uint8_t> pixels;
        lv_image_dsc_t dsc{};
        uint32_t width = 0;
        uint32_t height = 0;
        size_t source_size = 0;
    };
    std::shared_ptr<DecodedImage> decode_or_get_image(const std::string &key, const std::string &raw_bytes);
    void append_image_widget(lv_obj_t *parent,
                             const std::string &cache_key,
                             const std::string &caption,
                             bool auto_load,
                             const std::function<void()> &trigger_load);

    std::map<std::string, std::shared_ptr<DecodedImage>> decoded_images_;
    std::list<std::string> decoded_image_lru_;
    std::vector<std::shared_ptr<DecodedImage>> screen_images_;
};

}  // namespace rakazo
