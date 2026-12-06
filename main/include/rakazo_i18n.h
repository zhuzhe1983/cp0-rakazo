#pragma once

#include <string>

namespace rakazo {

enum class UiLang {
    En,
    ZhCn,
    Ja,
};

struct UiStrings {
    const char *app_title;
    const char *sign_in_title;
    const char *server_label;
    const char *email_label;
    const char *password_label;
    const char *otp_label;
    const char *auth_mode_password;
    const char *auth_mode_otp;
    const char *btn_test;
    const char *btn_sign_in;
    const char *btn_send_code;
    const char *btn_verify_code;
    const char *hint_form;
    const char *hint_compose;
    const char *hint_hold_esc;
    const char *hint_modal;

    const char *qa_space;
    const char *qa_refresh;
    const char *qa_approvals;
    const char *qa_settings;
    const char *qa_routines;
    const char *qa_back;
    const char *qa_older;
    const char *qa_reply;
    const char *qa_answer;
    const char *qa_confirm;
    const char *qa_stop;
    const char *qa_retry;
    const char *qa_run_now;
    const char *qa_toggle;
    const char *qa_voice;
    const char *qa_speak;
    const char *qa_mute;
    const char *qa_send;
    const char *qa_edit;
    const char *qa_cancel;

    const char *status_live;
    const char *status_connecting;
    const char *status_working;
    const char *status_waiting;
    const char *status_offline;
    const char *status_empty_roster;
    const char *status_empty_chat;
    const char *status_loading;
    const char *status_older_available;
    const char *status_send_failed;
    const char *status_needs_companion;

    const char *badge_pin;
    const char *badge_group;
    const char *badge_wait;
    const char *badge_busy;
    const char *badge_active;
    const char *badge_paused;

    const char *spaces_title;
    const char *approvals_title;
    const char *approvals_empty;
    const char *routines_title;
    const char *routines_empty;
    const char *settings_title;
    const char *compose_title;
    const char *compose_followup_title;
    const char *compose_placeholder;

    const char *set_server;
    const char *set_account;
    const char *set_language;
    const char *set_auto_read;
    const char *set_auto_speak;
    const char *set_vad_auto_stop;
    const char *set_voice_continuous;
    const char *set_mic_source;
    const char *set_voice_status;
    const char *set_stream_replies;
    const char *set_show_tools;
    const char *set_load_images;
    const char *set_auto_computer;
    const char *set_computer_status;
    const char *set_camera_skill;
    const char *set_reconnect;
    const char *set_edit_login;
    const char *set_sign_out;
    const char *lang_auto;
    const char *val_on;
    const char *val_off;
    const char *role_you;
    const char *role_bot;
    const char *ask_title_default;
    const char *ask_answered;
    const char *voice_rec_hint;
    const char *voice_transcribing;
    const char *voice_preparing;
    const char *voice_speaking;
    const char *voice_not_ready;
    const char *pc_connected;
    const char *pc_pairing;
    const char *pc_off;
    const char *skill_synced;
    const char *skill_syncing;
    const char *skill_local;
    const char *img_loading;
    const char *img_failed;
    const char *img_disabled;
};

UiLang detect_system_language();
UiLang resolve_language(const std::string &pref);
const UiStrings &ui_strings(UiLang lang);
const char *language_display_name(const std::string &pref, UiLang active);

}  // namespace rakazo
