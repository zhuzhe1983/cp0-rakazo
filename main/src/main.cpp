#include "lvgl/lvgl.h"
#include "compat/input_keys.h"
#include "keyboard_input.h"
#include "rakazo_client.h"
#include "rakazo_kandao_skill.h"
#include "rakazo_ui.h"

#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <pthread.h>
#include <string>
#include <unistd.h>

#if LV_USE_LINUX_FBDEV
#include <fcntl.h>
#include <linux/fb.h>
#include <sys/ioctl.h>
#endif

static volatile sig_atomic_t g_shutdown_requested = 0;

static void handle_signal(int sig) {
    (void)sig;
    g_shutdown_requested = 1;
    LVGL_RUN_FLAGE = 0;
}

static const char *getenv_default(const char *name, const char *dflt) {
    const char *v = std::getenv(name);
    return (v && v[0]) ? v : dflt;
}

static std::string get_executable_dir(const char *argv0) {
    char buf[1024] = {0};
    ssize_t n = readlink("/proc/self/exe", buf, sizeof(buf) - 1);
    std::string path = (n > 0) ? std::string(buf, static_cast<size_t>(n)) : (argv0 ? std::string(argv0) : "");
    size_t slash = path.rfind('/');
    return (slash != std::string::npos) ? path.substr(0, slash) : ".";
}

#if LV_USE_LINUX_FBDEV
static int detect_cardputer_fbdev(char *dev_path, size_t buf_size) {
    if (!dev_path || buf_size == 0) return -1;

    if (access("/dev/fb_lcd", F_OK) == 0) {
        std::snprintf(dev_path, buf_size, "/dev/fb_lcd");
        return 0;
    }

    FILE *fp = std::fopen("/proc/fb", "r");
    if (!fp) return -1;

    char line[256];
    int preferred_fb = -1;
    int geometry_fb = -1;
    int first_fb = -1;
    int count = 0;

    while (std::fgets(line, sizeof(line), fp) != nullptr) {
        int fb_num = -1;
        char driver[128] = {0};
        if (std::sscanf(line, "%d %127s", &fb_num, driver) != 2) continue;
        if (count == 0) first_fb = fb_num;
        count++;

        if (std::strcmp(driver, "fb_st7789v") == 0 ||
            std::strcmp(driver, "panel-mipi-dbid") == 0) {
            preferred_fb = fb_num;
            break;
        }

        char candidate[64];
        std::snprintf(candidate, sizeof(candidate), "/dev/fb%d", fb_num);
        int fd = open(candidate, O_RDONLY);
        if (fd >= 0) {
            struct fb_var_screeninfo vinfo;
            if (ioctl(fd, FBIOGET_VSCREENINFO, &vinfo) == 0 &&
                vinfo.xres == 320 && vinfo.yres == 170) {
                geometry_fb = fb_num;
            }
            close(fd);
        }
    }
    std::fclose(fp);

    int chosen = preferred_fb >= 0 ? preferred_fb : (geometry_fb >= 0 ? geometry_fb : (count == 1 ? first_fb : -1));
    if (chosen < 0) return -1;
    std::snprintf(dev_path, buf_size, "/dev/fb%d", chosen);
    return 0;
}

static void init_display() {
    char fbdev[64] = {0};
    const char *device = getenv_default("LV_LINUX_FBDEV_DEVICE", nullptr);
    if (!device && detect_cardputer_fbdev(fbdev, sizeof(fbdev)) == 0) {
        device = fbdev;
    }
    if (!device) {
        std::fprintf(stderr, "CardputerZero framebuffer not found\n");
        return;
    }
    std::fprintf(stderr, "Rakazo using framebuffer: %s\n", device);
    lv_display_t *disp = lv_linux_fbdev_create();
    if (!disp) {
        std::fprintf(stderr, "Failed to create fbdev display\n");
        return;
    }
    lv_linux_fbdev_set_file(disp, device);
}

static void keypad_read_cb(lv_indev_t *indev, lv_indev_data_t *data) {
    (void)indev;
    data->state = LV_INDEV_STATE_RELEASED;
    data->key = 0;
    data->continue_reading = false;

    struct key_item *key = nullptr;
    pthread_mutex_lock(&keyboard_mutex);
    if (!STAILQ_EMPTY(&keyboard_queue)) {
        key = STAILQ_FIRST(&keyboard_queue);
        STAILQ_REMOVE_HEAD(&keyboard_queue, entries);
    }
    data->continue_reading = !STAILQ_EMPTY(&keyboard_queue);
    pthread_mutex_unlock(&keyboard_mutex);

    if (!key) return;
    lv_obj_t *root = lv_screen_active();
    if (root && LV_EVENT_KEYBOARD != 0) {
        lv_obj_send_event(root, static_cast<lv_event_code_t>(LV_EVENT_KEYBOARD), key);
    }
    std::free(key);
}

static void init_input() {
    const char *kbd_dev = getenv_default("LV_LINUX_KEYBOARD_DEVICE",
                                         "/dev/input/by-path/platform-3f804000.i2c-event");
    if (kbd_dev) {
        pthread_t tid;
        if (pthread_create(&tid, nullptr, keyboard_read_thread, const_cast<char *>(kbd_dev)) == 0) {
            pthread_detach(tid);
        }
        lv_indev_t *indev = lv_indev_create();
        lv_indev_set_type(indev, LV_INDEV_TYPE_KEYPAD);
        lv_indev_set_read_cb(indev, keypad_read_cb);
    }
}

#elif LV_USE_SDL

static void init_display() {
    const int width = std::atoi(getenv_default("LV_SDL_VIDEO_WIDTH", "320"));
    const int height = std::atoi(getenv_default("LV_SDL_VIDEO_HEIGHT", "170"));
    lv_sdl_window_create(width, height);
}

static void init_input() {
    lv_sdl_mouse_create();
    lv_sdl_keyboard_create();
}

#else
#error Unsupported LVGL display backend
#endif

static void run_capture_scenario(rakazo::RakazoApp &app, const std::string &out_dir) {
    auto wait_ms = [&](int ms) {
        for (int i = 0; i < ms / 10; ++i) {
            app.tick();
            lv_timer_handler();
            usleep(10000);
        }
    };
    auto press = [&](uint32_t key_code, const char *utf8 = "") {
        struct key_item it = {};
        it.key_code = key_code;
        it.key_state = KBD_KEY_PRESSED;
        if (utf8 && utf8[0]) {
            std::snprintf(it.utf8, sizeof(it.utf8), "%s", utf8);
            it.codepoint = static_cast<unsigned char>(utf8[0]);
        }
        app.handle_key(it);
        it.key_state = KBD_KEY_RELEASED;
        app.handle_key(it);
        wait_ms(120);
    };

    // Wait for initial roster sync
    wait_ms(1200);
    app.capture_png(out_dir + "/rakazo-roster-320x170.png");

    // Open first bot chat (which has live messages, inline image, and pending approval card)
    press(KEY_ENTER);
    wait_ms(1200);
    // Scroll slightly upward so the inline image, bot text, and approval card are all visible
    press(KEY_UP);
    wait_ms(200);
    app.capture_png(out_dir + "/rakazo-chat-320x170.png");

    // Open approval modal via quick action 6
    press(KEY_6, "6");
    wait_ms(400);
    app.capture_png(out_dir + "/rakazo-approval-320x170.png");

    // Back to chat -> Back to roster -> Settings -> Login screen
    press(KEY_ESC);
    wait_ms(200);
    press(KEY_4, "4");
    wait_ms(250);
    press(KEY_7, "7");
    wait_ms(250);
    app.capture_png(out_dir + "/rakazo-settings-320x170.png");
    // Move to "Change Server / Login" (index 16)
    for (int i = 0; i < 16; ++i) press(KEY_X, "x");
    press(KEY_ENTER);
    wait_ms(300);
    app.capture_png(out_dir + "/rakazo-login-320x170.png");
}

int main(int argc, char **argv) {
    std::string capture_dir;
    std::string config_override;
    for (int i = 1; i < argc; ++i) {
        if (std::strcmp(argv[i], "--kandao-focus") == 0) {
            std::signal(SIGPIPE, SIG_IGN);
            std::vector<std::string> sub_args;
            for (int j = i + 1; j < argc; ++j) sub_args.emplace_back(argv[j]);
            return rakazo::run_kandao_focus_cli(sub_args);
        }
        if (std::strcmp(argv[i], "--capture-scenario") == 0 && i + 1 < argc) {
            capture_dir = argv[++i];
        } else if (std::strcmp(argv[i], "--config") == 0 && i + 1 < argc) {
            config_override = argv[++i];
        }
    }

    std::signal(SIGPIPE, SIG_IGN);
    struct sigaction sa;
    std::memset(&sa, 0, sizeof(sa));
    sa.sa_handler = handle_signal;
    sigemptyset(&sa.sa_mask);
    sigaction(SIGINT, &sa, nullptr);
    sigaction(SIGTERM, &sa, nullptr);

    lv_init();
    LV_EVENT_KEYBOARD = lv_event_register_id();

    init_display();
    init_input();

    rakazo::RakazoClient client(config_override);
    client.start();

    rakazo::RakazoApp app(client, get_executable_dir(argc > 0 ? argv[0] : ""));
    app.init();

    if (!capture_dir.empty()) {
        run_capture_scenario(app, capture_dir);
    } else {
        while (!g_shutdown_requested && LVGL_RUN_FLAGE && !app.quit_requested()) {
            app.tick();
            lv_timer_handler();
            usleep(5000);
        }
    }

    LVGL_RUN_FLAGE = 0;
    client.shutdown();
    return 0;
}
