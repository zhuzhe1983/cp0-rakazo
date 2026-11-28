#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <fcntl.h>
#include <unistd.h>
#include <poll.h>
#include <locale.h>
#include <stdbool.h>
#include <stdint.h>
#include <time.h>
#include <signal.h>
#include "keyboard_input.h"
#include "keyboard_keymap.h"
#include "compat/input_keys.h"
#include "lvgl/lvgl.h"

#if !LV_USE_SDL
#include <sys/timerfd.h>
#include <libinput.h>
#include <xkbcommon/xkbcommon.h>
#include <xkbcommon/xkbcommon-compose.h>
#endif

struct keyboard_queue_t keyboard_queue;
pthread_mutex_t keyboard_mutex = PTHREAD_MUTEX_INITIALIZER;
volatile int LVGL_HOME_KEY_FLAGE = 0;
volatile int LVGL_RUN_FLAGE = 1;
volatile uint32_t LV_EVENT_KEYBOARD = 0;

#if !LV_USE_SDL

#define EVDEV_KEYCODE_OFFSET   8
#define REPEAT_DELAY_MS      500
#define REPEAT_RATE_MS        35

static int open_restricted(const char *path, int flags, void *user_data) {
    (void)user_data;
    int fd = open(path, flags);
    if (fd < 0) fprintf(stderr, "Failed to open %s: %s\n", path, strerror(errno));
    return fd < 0 ? -errno : fd;
}
static void close_restricted(int fd, void *user_data) {
    (void)user_data;
    close(fd);
}
static const struct libinput_interface interface = {
    .open_restricted  = open_restricted,
    .close_restricted = close_restricted,
};

struct tca8418_keymap_entry {
    uint32_t    keycode;
    const char *sym_name;
    const char *utf8;
};
static const struct tca8418_keymap_entry tca8418_legacy_keymap[] = {
    { 183, "exclam",       "!"  },
    { 184, "at",           "@"  },
    { 185, "numbersign",   "#"  },
    { 186, "dollar",       "$"  },
    { 187, "percent",      "%"  },
    { 188, "asciicircum",  "^"  },
    { 189, "ampersand",    "&"  },
    { 190, "asterisk",     "*"  },
    { 191, "parenleft",    "("  },
    { 192, "parenright",   ")"  },
    { 193, "asciitilde",   "~"  },
    { 194, "grave",        "`"  },
    { 195, "plus",         "+"  },
    { 196, "minus",        "-"  },
    { 197, "slash",        "/"  },
    { 198, "backslash",    "\\" },
    { 199, "braceleft",    "{"  },
    { 200, "braceright",   "}"  },
    { 201, "bracketleft",  "["  },
    { 202, "bracketright", "]"  },
    { 203, "bar",          "|"  },
    { 204, "equal",        "="  },
    { 205, "colon",        ":"  },
    { 206, "semicolon",    ";"  },
    { 207, "underscore",   "_"  },
    { 208, "question",     "?"  },
    { 209, "less",         "<"  },
    { 210, "greater",      ">"  },
    { 211, "apostrophe",   "'"  },
    { 212, "quotedbl",     "\"" },
    { 213, "period",       "."  },
};

static const struct tca8418_keymap_entry *tca8418_legacy_lookup(uint32_t keycode) {
    size_t n = sizeof(tca8418_legacy_keymap) / sizeof(tca8418_legacy_keymap[0]);
    for (size_t i = 0; i < n; i++) {
        if (tca8418_legacy_keymap[i].keycode == keycode) return &tca8418_legacy_keymap[i];
    }
    return NULL;
}

struct kbd_ctx {
    struct libinput        *li;
    struct libinput_device *dev;
    struct xkb_context        *ctx;
    struct xkb_keymap         *keymap;
    struct xkb_state          *state;
    struct xkb_compose_table  *compose_table;
    struct xkb_compose_state  *compose_state;
    bool use_tca_keymap;
    bool runtime_keymap_loaded;
    struct tca8418_runtime_keymap runtime_keymap;
    int      repeat_fd;
    bool     repeating;
    struct key_item repeat_template;
};

static void uxkb_log(struct xkb_context *ctx, enum xkb_log_level level,
                     const char *fmt, va_list args)
{
    (void)ctx; (void)level;
    vfprintf(stderr, fmt, args);
}

static uint32_t get_mods(struct xkb_state *state) {
    uint32_t m = 0;
    if (xkb_state_mod_name_is_active(state, XKB_MOD_NAME_SHIFT, XKB_STATE_MODS_EFFECTIVE) > 0) m |= KBD_MOD_SHIFT;
    if (xkb_state_mod_name_is_active(state, XKB_MOD_NAME_CTRL,  XKB_STATE_MODS_EFFECTIVE) > 0) m |= KBD_MOD_CTRL;
    if (xkb_state_mod_name_is_active(state, XKB_MOD_NAME_ALT,   XKB_STATE_MODS_EFFECTIVE) > 0) m |= KBD_MOD_ALT;
    if (xkb_state_mod_name_is_active(state, XKB_MOD_NAME_LOGO,  XKB_STATE_MODS_EFFECTIVE) > 0) m |= KBD_MOD_LOGO;
    if (xkb_state_mod_name_is_active(state, XKB_MOD_NAME_CAPS,  XKB_STATE_MODS_EFFECTIVE) > 0) m |= KBD_MOD_CAPS;
    if (xkb_state_mod_name_is_active(state, XKB_MOD_NAME_NUM,   XKB_STATE_MODS_EFFECTIVE) > 0) m |= KBD_MOD_NUM;
    return m;
}

static void update_leds(struct kbd_ctx *kc) {
    enum libinput_led leds = 0;
    if (xkb_state_led_name_is_active(kc->state, XKB_LED_NAME_NUM) > 0) leds |= LIBINPUT_LED_NUM_LOCK;
    if (xkb_state_led_name_is_active(kc->state, XKB_LED_NAME_CAPS) > 0) leds |= LIBINPUT_LED_CAPS_LOCK;
    if (xkb_state_led_name_is_active(kc->state, XKB_LED_NAME_SCROLL) > 0) leds |= LIBINPUT_LED_SCROLL_LOCK;
    libinput_device_led_update(kc->dev, leds);
}

static void enqueue_key(const struct key_item *src) {
    struct key_item *elm = (struct key_item *)malloc(sizeof(*elm));
    if (!elm) return;
    *elm = *src;
    elm->flage = 0;
    pthread_mutex_lock(&keyboard_mutex);
    STAILQ_INSERT_TAIL(&keyboard_queue, elm, entries);
    pthread_mutex_unlock(&keyboard_mutex);
}

static void repeat_start(struct kbd_ctx *kc) {
    struct itimerspec ts = {
        .it_interval = { .tv_sec = 0, .tv_nsec = (long)REPEAT_RATE_MS  * 1000000L },
        .it_value    = { .tv_sec = 0, .tv_nsec = (long)REPEAT_DELAY_MS * 1000000L },
    };
    timerfd_settime(kc->repeat_fd, 0, &ts, NULL);
    kc->repeating = true;
}

static void repeat_stop(struct kbd_ctx *kc) {
    struct itimerspec ts = {0};
    timerfd_settime(kc->repeat_fd, 0, &ts, NULL);
    kc->repeating = false;
}

static int utf32_to_utf8(uint32_t cp, char *out, size_t n) {
    if (n < 1) return 0;
    if (cp < 0x80) {
        if (n < 2) return 0;
        out[0] = (char)cp; out[1] = '\0'; return 1;
    } else if (cp < 0x800) {
        if (n < 3) return 0;
        out[0] = (char)(0xC0 | (cp >> 6));
        out[1] = (char)(0x80 | (cp & 0x3F));
        out[2] = '\0'; return 2;
    } else if (cp < 0x10000) {
        if (n < 4) return 0;
        out[0] = (char)(0xE0 | (cp >> 12));
        out[1] = (char)(0x80 | ((cp >> 6) & 0x3F));
        out[2] = (char)(0x80 | (cp & 0x3F));
        out[3] = '\0'; return 3;
    } else if (cp < 0x110000) {
        if (n < 5) return 0;
        out[0] = (char)(0xF0 | (cp >> 18));
        out[1] = (char)(0x80 | ((cp >> 12) & 0x3F));
        out[2] = (char)(0x80 | ((cp >> 6) & 0x3F));
        out[3] = (char)(0x80 | (cp & 0x3F));
        out[4] = '\0'; return 4;
    }
    out[0] = '\0'; return 0;
}

static void process_key(struct kbd_ctx *kc, uint32_t code, int pressed)
{
    xkb_keycode_t keycode = code + EVDEV_KEYCODE_OFFSET;
    struct key_item item = {0};
    item.key_code  = code;
    item.key_state = pressed ? KBD_KEY_PRESSED : KBD_KEY_RELEASED;

    struct tca8418_keymap_entry runtime_entry = {0};
    const struct tca8418_keymap_entry *mapped = NULL;
    if (kc->use_tca_keymap) {
        if (kc->runtime_keymap_loaded) {
            const char *name = tca8418_runtime_keymap_lookup(&kc->runtime_keymap, code);
            if (name) {
                runtime_entry.keycode = code;
                runtime_entry.sym_name = name;
                mapped = &runtime_entry;
            }
        } else {
            mapped = tca8418_legacy_lookup(code);
        }
    }
    if (mapped) {
        xkb_keysym_t sym = xkb_keysym_from_name(mapped->sym_name, XKB_KEYSYM_NO_FLAGS);
        snprintf(item.sym_name, sizeof(item.sym_name), "%s", mapped->sym_name);
        item.keysym    = sym;
        item.codepoint = (sym != XKB_KEY_NoSymbol) ? xkb_keysym_to_utf32(sym) : 0;
        if (mapped->utf8)
            snprintf(item.utf8, sizeof(item.utf8), "%s", mapped->utf8);
        else
            utf32_to_utf8(item.codepoint, item.utf8, sizeof(item.utf8));
        item.mods = get_mods(kc->state);

        if (pressed) {
            kc->repeat_template = item;
            kc->repeat_template.key_state = KBD_KEY_REPEATED;
            repeat_start(kc);
        } else if (kc->repeating && kc->repeat_template.key_code == code) {
            repeat_stop(kc);
        }
        enqueue_key(&item);
        return;
    }

    const xkb_keysym_t *syms = NULL;
    int num = xkb_state_key_get_syms(kc->state, keycode, &syms);
    xkb_keysym_t one_sym = XKB_KEY_NoSymbol;
    if (num == 1) one_sym = xkb_state_key_get_one_sym(kc->state, keycode);
    else if (num > 1) one_sym = syms[0];

    enum xkb_compose_status cstatus = XKB_COMPOSE_NOTHING;
    bool compose_produced_utf8 = false;
    if (kc->compose_state && pressed) {
        xkb_compose_state_feed(kc->compose_state, one_sym);
        cstatus = xkb_compose_state_get_status(kc->compose_state);
        if (cstatus == XKB_COMPOSE_COMPOSED) {
            xkb_keysym_t csym = xkb_compose_state_get_one_sym(kc->compose_state);
            if (csym != XKB_KEY_NoSymbol) one_sym = csym;
            int n = xkb_compose_state_get_utf8(kc->compose_state, item.utf8, sizeof(item.utf8));
            if (n > 0) compose_produced_utf8 = true;
            if (csym == XKB_KEY_NoSymbol && !compose_produced_utf8) cstatus = XKB_COMPOSE_CANCELLED;
        }
        if (cstatus == XKB_COMPOSE_COMPOSED || cstatus == XKB_COMPOSE_CANCELLED)
            xkb_compose_state_reset(kc->compose_state);
    }

    enum xkb_state_component changed = xkb_state_update_key(
        kc->state, keycode, pressed ? XKB_KEY_DOWN : XKB_KEY_UP);
    if (changed & XKB_STATE_LEDS) update_leds(kc);

    if (cstatus == XKB_COMPOSE_COMPOSING || cstatus == XKB_COMPOSE_CANCELLED) return;
    if (num <= 0 && !compose_produced_utf8) return;

    xkb_keysym_get_name(one_sym, item.sym_name, sizeof(item.sym_name));
    item.keysym    = one_sym;
    item.codepoint = (one_sym != XKB_KEY_NoSymbol) ? xkb_keysym_to_utf32(one_sym) : 0;
    item.mods      = get_mods(kc->state);

    if (item.utf8[0] == '\0') {
        xkb_state_key_get_utf8(kc->state, keycode, item.utf8, sizeof(item.utf8));
        if (item.utf8[0] == '\0' && item.codepoint != 0)
            utf32_to_utf8(item.codepoint, item.utf8, sizeof(item.utf8));
        if (item.codepoint == 0)
            item.codepoint = xkb_state_key_get_utf32(kc->state, keycode);
    }

    if (pressed && xkb_keymap_key_repeats(kc->keymap, keycode)) {
        kc->repeat_template = item;
        kc->repeat_template.key_state = KBD_KEY_REPEATED;
        repeat_start(kc);
    } else if (!pressed && kc->repeating && kc->repeat_template.key_code == code) {
        repeat_stop(kc);
    }

    enqueue_key(&item);
}

static int init_xkb(struct kbd_ctx *kc, const char *layout, const char *locale)
{
    kc->ctx = xkb_context_new(XKB_CONTEXT_NO_FLAGS);
    if (!kc->ctx) return -1;
    xkb_context_set_log_fn(kc->ctx, uxkb_log);

    struct xkb_rule_names rmlvo = {
        .rules = "evdev", .model = NULL, .layout = layout ? layout : "us",
        .variant = NULL, .options = NULL,
    };
    kc->keymap = xkb_keymap_new_from_names(kc->ctx, &rmlvo, XKB_KEYMAP_COMPILE_NO_FLAGS);
    if (!kc->keymap) {
        struct xkb_rule_names empty = {0};
        kc->keymap = xkb_keymap_new_from_names(kc->ctx, &empty, XKB_KEYMAP_COMPILE_NO_FLAGS);
    }
    if (!kc->keymap) return -1;
    kc->state = xkb_state_new(kc->keymap);
    if (!kc->state) return -1;

    if (!locale || !*locale) {
        locale = getenv("LC_ALL");
        if (!locale || !*locale) locale = getenv("LC_CTYPE");
        if (!locale || !*locale) locale = getenv("LANG");
        if (!locale || !*locale) locale = "C";
    }
    kc->compose_table = xkb_compose_table_new_from_locale(kc->ctx, locale, XKB_COMPOSE_COMPILE_NO_FLAGS);
    if (kc->compose_table) {
        kc->compose_state = xkb_compose_state_new(kc->compose_table, XKB_COMPOSE_STATE_NO_FLAGS);
    }
    return 0;
}

static void free_xkb(struct kbd_ctx *kc) {
    if (kc->compose_state) xkb_compose_state_unref(kc->compose_state);
    if (kc->compose_table) xkb_compose_table_unref(kc->compose_table);
    if (kc->state)  xkb_state_unref(kc->state);
    if (kc->keymap) xkb_keymap_unref(kc->keymap);
    if (kc->ctx)    xkb_context_unref(kc->ctx);
}

void *keyboard_read_thread(void *argv) {
    STAILQ_INIT(&keyboard_queue);

    const char *device_path = argv ? (const char *)argv
        : "/dev/input/by-path/platform-3f804000.i2c-event";

    struct kbd_ctx kc = {0};
    kc.repeat_fd = -1;

    kc.li = libinput_path_create_context(&interface, NULL);
    if (!kc.li) goto out;

    kc.dev = libinput_path_add_device(kc.li, device_path);
    if (!kc.dev) goto out;
    if (!libinput_device_has_capability(kc.dev, LIBINPUT_DEVICE_CAP_KEYBOARD)) goto out;

    if (init_xkb(&kc, "us", NULL) < 0) goto out;

    const char *device_name = libinput_device_get_name(kc.dev);
    kc.use_tca_keymap = (device_name && strstr(device_name, "tca8418")) ||
                        strstr(device_path, "3f804000.i2c");
    if (kc.use_tca_keymap) {
        const char *map_path = getenv("LV_LINUX_KEYBOARD_MAP");
        if (!map_path || !*map_path)
            map_path = "/usr/share/keymaps/tca8418_keypad_m5stack_keymap.map";
        kc.runtime_keymap_loaded =
            tca8418_runtime_keymap_load(&kc.runtime_keymap, map_path) > 0;
    }

    kc.repeat_fd = timerfd_create(CLOCK_MONOTONIC, TFD_CLOEXEC | TFD_NONBLOCK);
    if (kc.repeat_fd < 0) goto out;

    int li_fd = libinput_get_fd(kc.li);
    struct pollfd pfds[2] = {
        { .fd = li_fd,        .events = POLLIN },
        { .fd = kc.repeat_fd, .events = POLLIN },
    };

    libinput_dispatch(kc.li);

    uint64_t escape_started_ms = 0;
    bool escape_exit_sent = false;
    while (LVGL_RUN_FLAGE) {
        int pr = poll(pfds, 2, escape_started_ms ? 50 : 200);
        if (pr < 0) {
            if (errno == EINTR) continue;
            break;
        }

        struct timespec now;
        clock_gettime(CLOCK_MONOTONIC, &now);
        uint64_t now_ms = (uint64_t)now.tv_sec * 1000u + (uint64_t)now.tv_nsec / 1000000u;
        if (escape_started_ms && !escape_exit_sent && now_ms - escape_started_ms >= 900) {
            escape_exit_sent = true;
            LVGL_RUN_FLAGE = 0;
            kill(getpid(), SIGINT);
        }

        if (pfds[0].revents & POLLIN) {
            libinput_dispatch(kc.li);
            struct libinput_event *ev;
            while ((ev = libinput_get_event(kc.li)) != NULL) {
                if (libinput_event_get_type(ev) == LIBINPUT_EVENT_KEYBOARD_KEY) {
                    struct libinput_event_keyboard *kev = libinput_event_get_keyboard_event(ev);
                    uint32_t code = libinput_event_keyboard_get_key(kev);
                    enum libinput_key_state ks = libinput_event_keyboard_get_key_state(kev);
                    if (code == KEY_ESC) {
                        LVGL_HOME_KEY_FLAGE = (ks == LIBINPUT_KEY_STATE_PRESSED) ? 1 : 0;
                        if (ks == LIBINPUT_KEY_STATE_PRESSED) {
                            if (!escape_started_ms) escape_started_ms = now_ms;
                        } else {
                            escape_started_ms = 0;
                            escape_exit_sent = false;
                        }
                    }
                    process_key(&kc, code, ks == LIBINPUT_KEY_STATE_PRESSED ? 1 : 0);
                }
                libinput_event_destroy(ev);
            }
        }

        if (pfds[1].revents & POLLIN) {
            uint64_t exp;
            while (read(kc.repeat_fd, &exp, sizeof(exp)) == sizeof(exp)) {
                if (kc.repeating) {
                    kc.repeat_template.mods = get_mods(kc.state);
                    enqueue_key(&kc.repeat_template);
                }
            }
        }
    }

out:
    if (kc.repeat_fd >= 0) close(kc.repeat_fd);
    free_xkb(&kc);
    if (kc.li) libinput_unref(kc.li);
    return NULL;
}

#else /* LV_USE_SDL */

#include "lvgl/src/drivers/sdl/lv_sdl_keyboard.h"
#include "lvgl/src/core/lv_group.h"
#include "lvgl/src/core/lv_obj.h"
#include "lvgl/src/core/lv_obj_event.h"
#include "lvgl/src/display/lv_display.h"
#include "lvgl/src/stdlib/lv_string.h"
#include "lvgl/src/misc/lv_text_private.h"
#include "lvgl/src/drivers/sdl/lv_sdl_private.h"

typedef struct {
    char buf[KEYBOARD_BUFFER_SIZE];
    bool dummy_read;
    uint32_t cur_scancode;
    uint32_t cur_keysym;
    uint32_t cur_mods;
    char     cur_sym_name[65];
    bool     cur_valid;
    uint32_t last_codepoint;
    char     last_utf8[8];
    size_t   last_utf8_len;
} lv_sdl_keyboard_t;

static void sdl_keyboard_read(lv_indev_t *indev, lv_indev_data_t *data);
static uint32_t keycode_to_ctrl_key(SDL_Keycode sdl_key);
static uint32_t sdl_key_to_input_key(SDL_Keycode sdl_key, SDL_Scancode scancode);
static void release_indev_cb(lv_event_t *e);

static void send_key_item_event(lv_sdl_keyboard_t *dev,
                                uint32_t codepoint,
                                const char *utf8, size_t utf8_len,
                                int key_state)
{
    struct key_item *elm = (struct key_item *)calloc(1, sizeof(struct key_item));
    if (!elm) return;

    elm->key_code  = dev->cur_scancode;
    elm->keysym    = dev->cur_keysym;
    elm->codepoint = codepoint;
    elm->mods      = dev->cur_mods;
    elm->key_state = key_state;
    if (elm->key_code == KEY_ESC) {
        LVGL_HOME_KEY_FLAGE = (key_state != KBD_KEY_RELEASED) ? 1 : 0;
    }

    if (dev->cur_sym_name[0]) {
        strncpy(elm->sym_name, dev->cur_sym_name, sizeof(elm->sym_name) - 1);
        elm->sym_name[sizeof(elm->sym_name) - 1] = '\0';
    }
    if (utf8 && utf8_len) {
        size_t n = utf8_len < sizeof(elm->utf8) - 1 ? utf8_len : sizeof(elm->utf8) - 1;
        memcpy(elm->utf8, utf8, n);
        elm->utf8[n] = '\0';
    }
    elm->flage = 1;

    lv_obj_t *root = lv_screen_active();
    if (root && LV_EVENT_KEYBOARD != 0) {
        lv_obj_send_event(root, (lv_event_code_t)LV_EVENT_KEYBOARD, elm);
    }
    free(elm);
}

lv_indev_t *lv_sdl_keyboard_create(void)
{
    lv_sdl_keyboard_t *dsc = (lv_sdl_keyboard_t *)lv_malloc_zeroed(sizeof(lv_sdl_keyboard_t));
    if (!dsc) return NULL;
    lv_indev_t *indev = lv_indev_create();
    if (!indev) {
        lv_free(dsc);
        return NULL;
    }
    lv_indev_set_type(indev, LV_INDEV_TYPE_KEYPAD);
    lv_indev_set_read_cb(indev, sdl_keyboard_read);
    lv_indev_set_driver_data(indev, dsc);
    lv_indev_set_mode(indev, LV_INDEV_MODE_EVENT);
    lv_indev_add_event_cb(indev, release_indev_cb, LV_EVENT_DELETE, indev);
    SDL_StartTextInput();
    return indev;
}

static void sdl_keyboard_read(lv_indev_t *indev, lv_indev_data_t *data)
{
    lv_sdl_keyboard_t *dev = (lv_sdl_keyboard_t *)lv_indev_get_driver_data(indev);
    const size_t len = lv_strlen(dev->buf);
    data->continue_reading = false;

    if (dev->dummy_read) {
        dev->dummy_read = false;
        data->state = LV_INDEV_STATE_RELEASED;
        data->key = dev->last_codepoint;
        if (dev->cur_valid) {
            send_key_item_event(dev, dev->last_codepoint,
                                dev->last_utf8_len ? dev->last_utf8 : NULL,
                                dev->last_utf8_len, KBD_KEY_RELEASED);
            dev->cur_valid = false;
        }
        dev->last_codepoint = 0;
        dev->last_utf8[0] = '\0';
        dev->last_utf8_len = 0;
    } else if (len > 0) {
        dev->dummy_read = true;
        data->state = LV_INDEV_STATE_PRESSED;
        uint32_t utf8_len = lv_text_encoded_size(dev->buf);
        if (utf8_len == 0) utf8_len = 1;
        uint32_t i = 0;
        uint32_t cp = lv_text_encoded_next(dev->buf, &i);
        if (cp == 0) cp = (uint8_t)dev->buf[0];
        data->key = cp;
        dev->last_codepoint = cp;
        size_t n = utf8_len < sizeof(dev->last_utf8) - 1 ? utf8_len : sizeof(dev->last_utf8) - 1;
        memcpy(dev->last_utf8, dev->buf, n);
        dev->last_utf8[n] = '\0';
        dev->last_utf8_len = n;
        send_key_item_event(dev, cp, dev->buf, utf8_len, KBD_KEY_PRESSED);
        lv_memmove(dev->buf, dev->buf + utf8_len, len - utf8_len + 1);
    } else {
        data->state = LV_INDEV_STATE_RELEASED;
    }
}

static void release_indev_cb(lv_event_t *e)
{
    lv_indev_t *indev = (lv_indev_t *)lv_event_get_user_data(e);
    lv_sdl_keyboard_t *dev = (lv_sdl_keyboard_t *)lv_indev_get_driver_data(indev);
    if (dev) {
        lv_indev_set_driver_data(indev, NULL);
        lv_indev_set_read_cb(indev, NULL);
        lv_free(dev);
    }
}

void lv_sdl_keyboard_handler(SDL_Event *event)
{
    uint32_t win_id = UINT32_MAX;
    switch (event->type) {
        case SDL_KEYDOWN:   win_id = event->key.windowID; break;
        case SDL_KEYUP:     win_id = event->key.windowID; break;
        case SDL_TEXTINPUT: win_id = event->text.windowID; break;
        default: return;
    }

    lv_display_t *disp = lv_sdl_get_disp_from_win_id(win_id);
    lv_indev_t *indev = lv_indev_get_next(NULL);
    while (indev) {
        if (lv_indev_get_read_cb(indev) == sdl_keyboard_read) {
            if (disp == NULL || lv_indev_get_display(indev) == disp) break;
        }
        indev = lv_indev_get_next(indev);
    }
    if (!indev) return;

    lv_sdl_keyboard_t *dsc = (lv_sdl_keyboard_t *)lv_indev_get_driver_data(indev);
    switch (event->type) {
        case SDL_KEYUP: {
            if (event->key.keysym.sym == SDLK_ESCAPE) {
                LVGL_HOME_KEY_FLAGE = 0;
                dsc->cur_scancode = KEY_ESC;
                dsc->cur_keysym = (uint32_t)SDLK_ESCAPE;
                dsc->cur_mods = 0;
                snprintf(dsc->cur_sym_name, sizeof(dsc->cur_sym_name), "Escape");
                send_key_item_event(dsc, LV_KEY_ESC, NULL, 0, KBD_KEY_RELEASED);
            }
            return;
        }
        case SDL_KEYDOWN: {
            SDL_Keycode sym = event->key.keysym.sym;
            SDL_Scancode sc = event->key.keysym.scancode;
            Uint16 md = event->key.keysym.mod;

            dsc->cur_scancode = sdl_key_to_input_key(sym, sc);
            dsc->cur_keysym = (uint32_t)sym;
            dsc->cur_mods = 0;
            if (md & KMOD_SHIFT) dsc->cur_mods |= KBD_MOD_SHIFT;
            if (md & KMOD_CTRL)  dsc->cur_mods |= KBD_MOD_CTRL;
            if (md & KMOD_ALT)   dsc->cur_mods |= KBD_MOD_ALT;
            if (md & KMOD_GUI)   dsc->cur_mods |= KBD_MOD_LOGO;

            const char *kname = SDL_GetKeyName(sym);
            if (kname) snprintf(dsc->cur_sym_name, sizeof(dsc->cur_sym_name), "%s", kname);
            else dsc->cur_sym_name[0] = '\0';
            dsc->cur_valid = true;

            if (sym == SDLK_ESCAPE) {
                send_key_item_event(dsc, LV_KEY_ESC, NULL, 0,
                                    event->key.repeat ? KBD_KEY_REPEATED : KBD_KEY_PRESSED);
                return;
            }

            const uint32_t ctrl_key = keycode_to_ctrl_key(sym);
            if (ctrl_key == '\0') {
                if ((md & (KMOD_CTRL | KMOD_GUI)) && sym == SDLK_v) {
                    const size_t blen = lv_strlen(dsc->buf);
                    if (blen < KEYBOARD_BUFFER_SIZE - 1) {
                        dsc->buf[blen] = 'v';
                        dsc->buf[blen + 1] = '\0';
                    }
                } else {
                    return;
                }
            } else {
                const size_t blen = lv_strlen(dsc->buf);
                if (blen < KEYBOARD_BUFFER_SIZE - 1) {
                    dsc->buf[blen] = (char)ctrl_key;
                    dsc->buf[blen + 1] = '\0';
                }
            }
            break;
        }
        case SDL_TEXTINPUT: {
            if (!dsc->cur_valid) {
                dsc->cur_scancode = 0;
                dsc->cur_keysym = 0;
                dsc->cur_mods = 0;
                dsc->cur_sym_name[0] = '\0';
                dsc->cur_valid = true;
            }
            const size_t total = lv_strlen(dsc->buf) + lv_strlen(event->text.text);
            if (total < KEYBOARD_BUFFER_SIZE - 1) lv_strcat(dsc->buf, event->text.text);
            break;
        }
        default: break;
    }

    size_t len = lv_strlen(dsc->buf);
    while (len) {
        lv_indev_read(indev);
        lv_indev_read(indev);
        len--;
    }
}

static uint32_t keycode_to_ctrl_key(SDL_Keycode sdl_key)
{
    switch (sdl_key) {
        case SDLK_RIGHT:
        case SDLK_KP_PLUS:    return LV_KEY_RIGHT;
        case SDLK_LEFT:
        case SDLK_KP_MINUS:   return LV_KEY_LEFT;
        case SDLK_UP:         return LV_KEY_UP;
        case SDLK_DOWN:       return LV_KEY_DOWN;
        case SDLK_ESCAPE:     return LV_KEY_ESC;
        case SDLK_BACKSPACE:  return LV_KEY_BACKSPACE;
        case SDLK_DELETE:     return LV_KEY_DEL;
        case SDLK_KP_ENTER:
        case '\r':            return LV_KEY_ENTER;
        case SDLK_TAB:        return 15;
        case SDLK_PAGEDOWN:   return LV_KEY_NEXT;
        case SDLK_PAGEUP:     return LV_KEY_PREV;
        case SDLK_HOME:       return LV_KEY_HOME;
        case SDLK_END:        return LV_KEY_END;
        default:              return '\0';
    }
}

static uint32_t sdl_key_to_input_key(SDL_Keycode sdl_key, SDL_Scancode scancode)
{
    switch (sdl_key) {
        case SDLK_RIGHT:
        case SDLK_KP_PLUS:   return KEY_RIGHT;
        case SDLK_LEFT:
        case SDLK_KP_MINUS:  return KEY_LEFT;
        case SDLK_UP:        return KEY_UP;
        case SDLK_DOWN:      return KEY_DOWN;
        case SDLK_ESCAPE:    return KEY_ESC;
        case SDLK_BACKSPACE: return KEY_BACKSPACE;
        case SDLK_DELETE:    return KEY_DELETE;
        case SDLK_KP_ENTER:
        case SDLK_RETURN:    return KEY_ENTER;
        case SDLK_TAB:       return KEY_TAB;
        case SDLK_PAGEDOWN:  return KEY_PAGEDOWN;
        case SDLK_PAGEUP:    return KEY_PAGEUP;
        case SDLK_HOME:      return KEY_HOME;
        case SDLK_END:       return KEY_END;
        case SDLK_1:         return KEY_1;
        case SDLK_2:         return KEY_2;
        case SDLK_3:         return KEY_3;
        case SDLK_4:         return KEY_4;
        case SDLK_5:         return KEY_5;
        case SDLK_6:         return KEY_6;
        case SDLK_7:         return KEY_7;
        case SDLK_8:         return KEY_8;
        case SDLK_9:         return KEY_9;
        case SDLK_0:         return KEY_0;
        case SDLK_f:         return KEY_F;
        case SDLK_z:         return KEY_Z;
        case SDLK_x:         return KEY_X;
        case SDLK_c:         return KEY_C;
        default:             return (uint32_t)scancode;
    }
}

void *keyboard_read_thread(void *argv) {
    (void)argv;
    return NULL;
}

#endif
