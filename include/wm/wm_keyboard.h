#pragma once

#include <wayland-server.h>
#include <wlr/types/wlr_input_device.h>
#include <wlr/types/wlr_keyboard.h>
#include <xkbcommon/xkbcommon.h>

#define WM_KEY_NAME_LENGTH 256

struct wm_seat;
struct wm_config;

struct wm_keyboard {
    struct wl_list link;   // wm_seat::wm_keyboards
    struct wm_seat* wm_seat;

    struct wlr_input_device* wlr_input_device;
    struct wlr_keyboard* wlr_keyboard;

    struct wl_listener destroy;
    struct wl_listener key;
    struct wl_listener modifiers;

    /* Pressed, but kept from clients - i.e. part of a shortcut. They do not get to know about the release either */
    uint32_t captured[WLR_KEYBOARD_KEYS_CAP];
    size_t n_captured;

    uint32_t layout; // As of the last event
};

void wm_keyboard_init(struct wm_keyboard* keyboard, struct wm_seat* seat, struct wlr_input_device* input_device);
void wm_keyboard_destroy(struct wm_keyboard* keyboard);
void wm_keyboard_reconfigure(struct wm_keyboard* keyboard);

/* What key bindings call it, i.e. without modifiers. Returns the first keysym */
xkb_keysym_t wm_keyboard_get_key_name(struct wlr_keyboard* keyboard, uint32_t keycode, char name[static WM_KEY_NAME_LENGTH]);

/* Returns NULL if there is no keymap with these names */
struct xkb_keymap* wm_keyboard_create_keymap(struct wm_config* config);

/* Keys which are pressed as far as clients are concerned, returns their number */
size_t wm_keyboard_get_client_keycodes(struct wm_keyboard* keyboard, uint32_t keycodes[WLR_KEYBOARD_KEYS_CAP]);
