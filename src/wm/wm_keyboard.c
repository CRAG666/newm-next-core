#define _POSIX_C_SOURCE 200809L

#include <assert.h>
#include <wayland-server.h>
#include <wlr/util/log.h>
#include <wlr/backend.h>
#include <wlr/backend/session.h>
#include <xkbcommon/xkbcommon.h>

#include "wm/wm_ipc.h"
#include "wm/wm_keyboard.h"
#include "wm/wm_seat.h"
#include "wm/wm_server.h"
#include "wm/wm_config.h"
#include "wm/wm_cursor.h"
#include "wm/wm_protocols.h"
#include "wm/wm.h"


#define KEYS_STRING_LENGTH 256

/*
 * Callbacks
 */
static void handle_destroy(struct wl_listener* listener, void* data){
    struct wm_keyboard* keyboard = wl_container_of(listener, keyboard, destroy);
    wm_keyboard_destroy(keyboard);
}

static void add_captured(struct wm_keyboard* keyboard, uint32_t keycode){
    if(keyboard->n_captured < WLR_KEYBOARD_KEYS_CAP){
        keyboard->captured[keyboard->n_captured++] = keycode;
    }
}

static bool is_captured(struct wm_keyboard* keyboard, uint32_t keycode){
    for(size_t i=0; i<keyboard->n_captured; i++){
        if(keyboard->captured[i] == keycode) return true;
    }
    return false;
}

static void remove_captured(struct wm_keyboard* keyboard, uint32_t keycode){
    for(size_t i=0; i<keyboard->n_captured; i++){
        if(keyboard->captured[i] == keycode){
            keyboard->captured[i] = keyboard->captured[--keyboard->n_captured];
            return;
        }
    }
}

static bool shortcuts_inhibited(struct wm_keyboard* keyboard){
    return wm_protocols_shortcuts_inhibited(keyboard->wm_seat->wm_server->wm_protocols, keyboard->wm_seat->wlr_seat);
}

static void handle_key(struct wl_listener* listener, void* data){
    struct wm_keyboard* keyboard = wl_container_of(listener, keyboard, key);
    struct wlr_keyboard_key_event* event = data;

    wm_seat_notify_activity(keyboard->wm_seat);

    /*
     * Until it is known what happens to a key it counts as captured, as the callback might move the focus: The next client is told
     * which keys are pressed, and would wait for the release of this one forever
     */
    bool pressed = event->state == WL_KEYBOARD_KEY_STATE_PRESSED;
    bool was_captured = is_captured(keyboard, event->keycode);
    remove_captured(keyboard, event->keycode);
    if(pressed) add_captured(keyboard, event->keycode);

    xkb_keycode_t keycode = event->keycode + 8;
    size_t keysyms_len;
    const xkb_keysym_t* keysyms;

    xkb_layout_index_t layout_index = xkb_state_key_get_layout(
            keyboard->wlr_keyboard->xkb_state, keycode);
    keysyms_len = xkb_keymap_key_get_syms_by_level(
            keyboard->wlr_keyboard->keymap,
            keycode, layout_index, 0, &keysyms);

    /* Translated logic consuming modifiers */
    size_t keysyms_trans_len;
    const xkb_keysym_t* keysyms_trans;
    keysyms_trans_len = xkb_state_key_get_syms(
            keyboard->wlr_keyboard->xkb_state, keycode, &keysyms_trans);

    /* Copied from sway - switch VT on CTRL-ALT-Fx */
    for (size_t i = 0; i < keysyms_trans_len; ++i) {
        xkb_keysym_t keysym = keysyms_trans[i];
        if (keysym >= XKB_KEY_XF86Switch_VT_1 &&
            keysym <= XKB_KEY_XF86Switch_VT_12) {
            struct wlr_session *session = keyboard->wm_seat->wm_server->wlr_session;
            if (session) {
                unsigned vt = keysym - XKB_KEY_XF86Switch_VT_1 + 1;
                wlr_session_change_vt(session, vt);
            }
            return;
        }
    }

    char keys[KEYS_STRING_LENGTH] = { 0 };
    size_t at=0;
    for(size_t i=0; i<keysyms_len; i++){
        at += xkb_keysym_get_name(keysyms[i], keys + at, KEYS_STRING_LENGTH - at);
    }
    assert(at < KEYS_STRING_LENGTH - 1);


    if(keyboard->wm_seat->wm_server->wm_config->debug){
        if(!strcmp(keys, "F1") && event->state == WL_KEYBOARD_KEY_STATE_PRESSED){
            wm_server_printf(stderr, keyboard->wm_seat->wm_server);
        }
    }

    bool captured = !shortcuts_inhibited(keyboard) && wm_callback_key(event, keys);
    if(pressed){
        if(captured) return;
        remove_captured(keyboard, event->keycode);
    }else if(was_captured){
        return;
    }
    if(pressed && keyboard->wm_seat->wm_server->wm_config->hide_cursor_while_typing && keysyms_len && !(keysyms[0] >= XKB_KEY_Shift_L && keysyms[0] <= XKB_KEY_Hyper_R)){
        wm_cursor_set_typing(keyboard->wm_seat->wm_cursor, true);
    }

    /* Clients have seen this key being pressed, so they need the release no matter what */

    wm_seat_dispatch_key(keyboard->wm_seat, keyboard->wlr_keyboard, event);
}

static void handle_modifiers(struct wl_listener* listener, void* data){
    struct wm_keyboard* keyboard = wl_container_of(listener, keyboard, modifiers);

    if(keyboard->layout != keyboard->wlr_keyboard->modifiers.group){
        keyboard->layout = keyboard->wlr_keyboard->modifiers.group;
        wm_ipc_input_event(keyboard->wm_seat->wm_server, keyboard->wlr_input_device, "layout");
    }

    if(!shortcuts_inhibited(keyboard) && wm_callback_modifiers(&keyboard->wlr_keyboard->modifiers)){
        return;
    }

    wm_seat_dispatch_modifiers(keyboard->wm_seat, keyboard->wlr_keyboard);
}

/*
 * Class implementation
 */
void wm_keyboard_init(struct wm_keyboard* keyboard, struct wm_seat* seat, struct wlr_input_device* input_device){
    keyboard->wm_seat = seat;
    keyboard->n_captured = 0;
    keyboard->wlr_input_device = input_device;
    keyboard->wlr_keyboard = wlr_keyboard_from_input_device(input_device);

    wm_keyboard_reconfigure(keyboard);

    /* Handlers */
    keyboard->destroy.notify = handle_destroy;
    wl_signal_add(&keyboard->wlr_input_device->events.destroy, &keyboard->destroy);

    keyboard->key.notify = handle_key;
    wl_signal_add(&keyboard->wlr_keyboard->events.key, &keyboard->key);

    keyboard->modifiers.notify = handle_modifiers;
    wl_signal_add(&keyboard->wlr_keyboard->events.modifiers, &keyboard->modifiers);
}

size_t wm_keyboard_get_client_keycodes(struct wm_keyboard* keyboard, uint32_t keycodes[WLR_KEYBOARD_KEYS_CAP]){
    size_t n = 0;
    for(size_t i=0; i<keyboard->wlr_keyboard->num_keycodes; i++){
        uint32_t keycode = keyboard->wlr_keyboard->keycodes[i];
        if(!is_captured(keyboard, keycode)) keycodes[n++] = keycode;
    }
    return n;
}

void wm_keyboard_destroy(struct wm_keyboard* keyboard){
    wm_ipc_input_event(keyboard->wm_seat->wm_server, keyboard->wlr_input_device, "removed");
    wl_list_remove(&keyboard->destroy.link);
    wl_list_remove(&keyboard->key.link);
    wl_list_remove(&keyboard->modifiers.link);
    wl_list_remove(&keyboard->link);
}

static struct xkb_keymap* create_keymap(struct wm_config* config){
    struct xkb_rule_names rules = { .model = config->xkb_model, .layout = config->xkb_layout,
        .variant = config->xkb_variant, .options = config->xkb_options };
    struct xkb_context* context = xkb_context_new(XKB_CONTEXT_NO_FLAGS);
    assert(context);
    struct xkb_keymap* keymap = xkb_map_new_from_names(context, &rules, XKB_KEYMAP_COMPILE_NO_FLAGS);
    xkb_context_unref(context);
    return keymap;
}

bool wm_keyboard_test_keymap(struct wm_config* config){
    struct xkb_keymap* keymap = create_keymap(config);
    xkb_keymap_unref(keymap);
    return keymap;
}

void wm_keyboard_reconfigure(struct wm_keyboard* keyboard){
    struct wm_config* config = keyboard->wm_seat->wm_server->wm_config;
    struct xkb_keymap* keymap = create_keymap(config);
    if(!keymap){
        wlr_log(WLR_ERROR, "Could not load keymap for %s / %s / %s", config->xkb_model, config->xkb_layout, config->xkb_options);
        return;
    }
    wlr_keyboard_set_keymap(keyboard->wlr_keyboard, keymap);
    wlr_keyboard_set_repeat_info(keyboard->wlr_keyboard, config->repeat_rate, config->repeat_delay);
    xkb_keymap_unref(keymap);
}
