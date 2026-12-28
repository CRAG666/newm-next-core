#ifndef WM_INPUT_METHOD_H
#define WM_INPUT_METHOD_H

#include <stdbool.h>
#include <wayland-server.h>

struct wm_server;
struct wlr_surface;
struct wlr_keyboard;
struct wlr_keyboard_key_event;

/* Connects text-input-v3 (applications) to input-method-v2 (fcitx5, ibus, on-screen keyboards, ...) */
struct wm_input_method {
    struct wm_server* wm_server;
    struct wlr_input_method_v2* wlr_input_method; // NULL if there is none
    struct wlr_surface* focused; // Keyboard focus

    struct wl_list text_inputs; // wm_text_input::link
    struct wl_list popups; // wm_input_method_popup::link

    struct wl_listener new_text_input;
    struct wl_listener new_input_method;
    struct wl_listener focused_destroy;

    struct wl_listener commit;
    struct wl_listener grab_keyboard;
    struct wl_listener new_popup;
    struct wl_listener destroy;
    struct wl_listener grab_destroy;
};

void wm_input_method_init(struct wm_input_method* input_method, struct wm_server* server);
void wm_input_method_destroy(struct wm_input_method* input_method);

void wm_input_method_set_focus(struct wm_input_method* input_method, struct wlr_surface* surface);

/* Return true if the input method takes care of it */
bool wm_input_method_handle_key(struct wm_input_method* input_method, struct wlr_keyboard* keyboard, struct wlr_keyboard_key_event* event);
bool wm_input_method_handle_modifiers(struct wm_input_method* input_method, struct wlr_keyboard* keyboard);

#endif
