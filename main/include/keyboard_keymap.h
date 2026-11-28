#ifndef RAKAZO_KEYBOARD_KEYMAP_H
#define RAKAZO_KEYBOARD_KEYMAP_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define TCA8418_RUNTIME_KEY_COUNT 768
#define TCA8418_RUNTIME_SYMBOL_SIZE 32

struct tca8418_runtime_keymap {
    char symbols[TCA8418_RUNTIME_KEY_COUNT][TCA8418_RUNTIME_SYMBOL_SIZE];
};

/* Read unmodified image's "keycode N = keysym" entries.
 * Returns number of usable entries, or -1 if file cannot be read. */
int tca8418_runtime_keymap_load(struct tca8418_runtime_keymap *map, const char *path);
const char *tca8418_runtime_keymap_lookup(const struct tca8418_runtime_keymap *map, uint32_t code);

#ifdef __cplusplus
}
#endif

#endif
