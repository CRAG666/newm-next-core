#define _POSIX_C_SOURCE 200809L

#include <assert.h>
#include <stdlib.h>
#include <wlr/types/wlr_cursor_shape_v1.h>
#include <wlr/types/wlr_data_device.h>
#include <wlr/types/wlr_primary_selection.h>
#include <wlr/types/wlr_switch.h>
#include <wlr/util/log.h>
#include "wm/wm.h"
#include "wm/wm_util.h"
#include "wm/wm_seat.h"
#include "wm/wm_view_layer.h"
#include "wm/wm_view.h"
#include "wm/wm_server.h"
#include "wm/wm_keyboard.h"
#include "wm/wm_pointer.h"
#include "wm/wm_cursor.h"
#include "wm/wm_config.h"
#include "wm/wm_drag.h"
#include "wm/wm_input_method.h"
#include "wm/wm_ipc.h"
#include "wm/wm_session_lock.h"
#include "wm/wm_tablet.h"

/*
 * Callbacks
 */
static void handle_request_start_drag(struct wl_listener* listener, void* data){
    wlr_log(WLR_DEBUG, "Handling request start drag");
    struct wm_seat* seat = wl_container_of(listener, seat, request_start_drag);
    struct wlr_seat_request_start_drag_event* event = data;

    if(wlr_seat_validate_pointer_grab_serial(seat->wlr_seat, event->origin, event->serial)){
        wlr_seat_start_pointer_drag(seat->wlr_seat, event->drag, event->serial);
    }else{
        wlr_log(WLR_DEBUG, "Failed to validate pointer grab");
        wlr_data_source_destroy(event->drag->source);
    }
}

static void handle_start_drag(struct wl_listener* listener, void* data){
    wlr_log(WLR_DEBUG, "Starting drag");
    struct wm_seat* seat = wl_container_of(listener, seat, start_drag);
    struct wlr_drag* wlr_drag = data;

    struct wm_drag* drag = calloc(1, sizeof(struct wm_drag));
    wm_drag_init(drag, seat, wlr_drag);

    seat->seatop_down.active = false;
}

static void handle_request_set_selection(struct wl_listener* listener, void* data){
    struct wm_seat* seat = wl_container_of(listener, seat, request_set_selection);
    struct wlr_seat_request_set_selection_event* event = data;

    wlr_seat_set_selection(seat->wlr_seat, event->source, event->serial);
}

/* Also by programs like wl-copy, which do not request it */
static void handle_set_selection(struct wl_listener* listener, void* data){
    struct wm_seat* seat = wl_container_of(listener, seat, set_selection);
    if(seat->wlr_seat->selection_source) seat->copied_msec = wm_now_msec();
}

static void handle_request_set_primary_selection(struct wl_listener* listener, void* data){
    struct wm_seat* seat = wl_container_of(listener, seat, request_set_primary_selection);
    struct wlr_seat_request_set_primary_selection_event* event = data;

    wlr_seat_set_primary_selection(seat->wlr_seat, event->source, event->serial);
}

/* Following sway */
static bool has_pointer_focus(struct wm_seat* seat, struct wlr_seat_client* client){
    struct wlr_surface* focused = seat->wlr_seat->pointer_state.focused_surface;
    return focused && wl_resource_get_client(focused->resource) == client->client;
}

static void handle_request_set_cursor(struct wl_listener* listener, void* data){
    struct wm_seat* seat = wl_container_of(listener, seat, request_set_cursor);
    struct wlr_seat_pointer_request_set_cursor_event* event = data;

    if(!has_pointer_focus(seat, event->seat_client)){
        wlr_log(WLR_DEBUG, "Denying request to set cursor from unfocused client");
        return;
    }

    if(event->surface){
        wm_cursor_set_image_surface(seat->wm_cursor, event->surface, event->hotspot_x, event->hotspot_y);
    }else{
        /* The client wants no cursor, e.g. a game or while typing */
        wm_cursor_set_image(seat->wm_cursor, NULL);
    }
}

static void handle_request_set_shape(struct wl_listener* listener, void* data){
    struct wm_seat* seat = wl_container_of(listener, seat, request_set_shape);
    struct wlr_cursor_shape_manager_v1_request_set_shape_event* event = data;

    if(event->device_type != WLR_CURSOR_SHAPE_MANAGER_V1_DEVICE_TYPE_POINTER) return;
    if(!has_pointer_focus(seat, event->seat_client)){
        wlr_log(WLR_DEBUG, "Denying request to set cursor shape from unfocused client");
        return;
    }

    wm_cursor_set_image(seat->wm_cursor, wlr_cursor_shape_v1_name(event->shape));
}

static void handle_pointer_focus_change(struct wl_listener* listener, void* data){
    struct wm_seat* seat = wl_container_of(listener, seat, pointer_focus_change);
    wm_cursor_update_constraint(seat->wm_cursor);
}

static void handle_keyboard_focus_change(struct wl_listener* listener, void* data){
    struct wm_seat* seat = wl_container_of(listener, seat, keyboard_focus_change);
    wm_cursor_update_constraint(seat->wm_cursor);
    wm_input_method_set_focus(seat->wm_server->wm_input_method, seat->wlr_seat->keyboard_state.focused_surface);
}

static void handle_destroy(struct wl_listener* listener, void* data){
	wlr_log(WLR_DEBUG, "Destroying seat...");
    struct wm_seat* seat = wl_container_of(listener, seat, destroy);
    wm_seat_destroy(seat);
}

/* The lid of a laptop */
struct wm_switch {
    struct wm_seat* wm_seat;
    struct wlr_input_device* wlr_input_device;
    struct wl_listener toggle;
    struct wl_listener destroy;
};

static void handle_switch_toggle(struct wl_listener* listener, void* data){
    struct wm_switch* device = wl_container_of(listener, device, toggle);
    const struct wlr_switch_toggle_event* event = data;
    wm_seat_notify_activity(device->wm_seat);
    if(event->switch_type == WLR_SWITCH_TYPE_LID) wm_callback_lid(event->switch_state == WLR_SWITCH_STATE_ON);
}

static void handle_switch_destroy(struct wl_listener* listener, void* data){
    struct wm_switch* device = wl_container_of(listener, device, destroy);
    wm_ipc_input_event(device->wm_seat->wm_server, device->wlr_input_device, "removed");
    wl_list_remove(&device->toggle.link);
    wl_list_remove(&device->destroy.link);
    free(device);
}

static void add_switch(struct wm_seat* seat, struct wlr_switch* wlr_switch){
    struct wm_switch* device = calloc(1, sizeof(struct wm_switch));
    assert(device);
    device->wm_seat = seat;
    device->wlr_input_device = &wlr_switch->base;
    device->toggle.notify = handle_switch_toggle;
    wl_signal_add(&wlr_switch->events.toggle, &device->toggle);
    device->destroy.notify = handle_switch_destroy;
    wl_signal_add(&wlr_switch->base.events.destroy, &device->destroy);
}

/*
 * Class implementation
 */
static void load_keymap(struct wm_seat* seat){
    struct wm_config* config = seat->wm_server->wm_config;
    struct xkb_keymap* keymap = wm_keyboard_create_keymap(config);
    if(!keymap){
        wlr_log(WLR_ERROR, "Could not load keymap for %s / %s / %s", config->xkb_model, config->xkb_layout, config->xkb_options);
        return;
    }
    xkb_keymap_unref(seat->keymap);
    seat->keymap = keymap;
}

void wm_seat_init(struct wm_seat* seat, struct wm_server* server, struct wm_layout* layout){
    seat->wm_server = server;
    wl_list_init(&seat->wm_keyboards);
    seat->keymap = NULL;
    load_keymap(seat);
    wl_list_init(&seat->wm_pointers);

    seat->wlr_seat = wlr_seat_create(server->wl_display, "default");
    assert(seat->wlr_seat);
    /* Even without any device, see wm_remote */
    wlr_seat_set_capabilities(seat->wlr_seat, WL_SEAT_CAPABILITY_KEYBOARD | WL_SEAT_CAPABILITY_POINTER);

    seat->wm_cursor = calloc(1, sizeof(struct wm_cursor));
    wm_cursor_init(seat->wm_cursor, seat, layout);

    seat->wm_tablet_manager = calloc(1, sizeof(struct wm_tablet_manager));
    wm_tablet_manager_init(seat->wm_tablet_manager, seat);

    seat->request_start_drag.notify = handle_request_start_drag;
    wl_signal_add(&seat->wlr_seat->events.request_start_drag, &seat->request_start_drag);

    seat->start_drag.notify = handle_start_drag;
    wl_signal_add(&seat->wlr_seat->events.start_drag, &seat->start_drag);

    seat->request_set_selection.notify = handle_request_set_selection;
    wl_signal_add(&seat->wlr_seat->events.request_set_selection, &seat->request_set_selection);

    seat->set_selection.notify = handle_set_selection;
    wl_signal_add(&seat->wlr_seat->events.set_selection, &seat->set_selection);

    seat->request_set_primary_selection.notify = handle_request_set_primary_selection;
    wl_signal_add(&seat->wlr_seat->events.request_set_primary_selection, &seat->request_set_primary_selection);

    seat->request_set_cursor.notify = handle_request_set_cursor;
    wl_signal_add(&seat->wlr_seat->events.request_set_cursor, &seat->request_set_cursor);

    struct wlr_cursor_shape_manager_v1* cursor_shape_manager = wlr_cursor_shape_manager_v1_create(server->wl_display, 2);
    assert(cursor_shape_manager);
    seat->request_set_shape.notify = handle_request_set_shape;
    wl_signal_add(&cursor_shape_manager->events.request_set_shape, &seat->request_set_shape);

    seat->pointer_focus_change.notify = handle_pointer_focus_change;
    wl_signal_add(&seat->wlr_seat->pointer_state.events.focus_change, &seat->pointer_focus_change);

    seat->keyboard_focus_change.notify = handle_keyboard_focus_change;
    wl_signal_add(&seat->wlr_seat->keyboard_state.events.focus_change, &seat->keyboard_focus_change);

    seat->destroy.notify = handle_destroy;
    wl_signal_add(&seat->wlr_seat->events.destroy, &seat->destroy);
}

void wm_seat_destroy(struct wm_seat* seat) {
    xkb_keymap_unref(seat->keymap);
    wl_list_remove(&seat->request_start_drag.link);
    wl_list_remove(&seat->start_drag.link);
    wl_list_remove(&seat->request_set_selection.link);
    wl_list_remove(&seat->set_selection.link);
    wl_list_remove(&seat->request_set_primary_selection.link);
    wl_list_remove(&seat->request_set_cursor.link);
    wl_list_remove(&seat->request_set_shape.link);
    wl_list_remove(&seat->pointer_focus_change.link);
    wl_list_remove(&seat->keyboard_focus_change.link);
    wl_list_remove(&seat->destroy.link);

    wm_tablet_manager_destroy(seat->wm_tablet_manager);
    free(seat->wm_tablet_manager);
    wm_cursor_destroy(seat->wm_cursor);
    free(seat->wm_cursor);

    wlr_seat_destroy(seat->wlr_seat);
}

void wm_seat_add_input_device(struct wm_seat* seat, struct wlr_input_device* input_device){
    switch(input_device->type){
    case WLR_INPUT_DEVICE_KEYBOARD:
        wlr_log(WLR_DEBUG, "[KEYBOARD] New keyboard");

        struct wm_keyboard* keyboard = calloc(1, sizeof(struct wm_keyboard));
        wm_keyboard_init(keyboard, seat, input_device);
        wl_list_insert(&seat->wm_keyboards, &keyboard->link);

        wlr_seat_set_keyboard(seat->wlr_seat, keyboard->wlr_keyboard);
        break;

    case WLR_INPUT_DEVICE_POINTER:
        wlr_log(WLR_DEBUG, "[POINTER] New pointer");

        struct wm_pointer* pointer = calloc(1, sizeof(struct wm_pointer));
        wm_pointer_init(pointer, seat, input_device);
        wl_list_insert(&seat->wm_pointers, &pointer->link);

        wm_cursor_add_pointer(seat->wm_cursor, pointer);
        break;
    case WLR_INPUT_DEVICE_TOUCH:
      wlr_log(WLR_DEBUG,"[TOUCH] New touch device");
      wlr_log(WLR_INFO,"[TOUCH] touch is currently WIP ~> refusing touch data");
      break;
    case WLR_INPUT_DEVICE_TABLET:
        wm_tablet_manager_add_tablet(seat->wm_tablet_manager, input_device);
        break;
    case WLR_INPUT_DEVICE_TABLET_PAD:
        wm_tablet_manager_add_pad(seat->wm_tablet_manager, input_device);
        break;
    case WLR_INPUT_DEVICE_SWITCH:
        add_switch(seat, wlr_switch_from_input_device(input_device));
        break;
    }

    wm_ipc_input_event(seat->wm_server, input_device, "added");
}

void wm_seat_clear_focus(struct wm_seat* seat){
    wm_seat_focus_surface(seat, NULL);
}

void wm_seat_focus_surface(struct wm_seat* seat, struct wlr_surface* surface){
    struct wlr_surface* prev = seat->wlr_seat->keyboard_state.focused_surface;
    if(prev == surface){
        return;
    }

    struct wm_session_lock* session_lock = seat->wm_server->wm_session_lock;
    bool on_lock_screen = session_lock->active && surface;
    if(on_lock_screen && !wm_session_lock_owns(session_lock, surface)) return;

    struct wm_view* prev_view = NULL;
    if(prev) prev_view = wm_server_view_for_surface(seat->wm_server, prev);

    struct wm_view* view = NULL;
    if(surface) view = wm_server_view_for_surface(seat->wm_server, surface);

    /* Bars, notifications, ... and their menus - whatever is focused keeps the keyboard while the pointer is on them */
    if(view && wm_view_layer_refuses_keyboard(view)) return;
    if(view && prev_view && wm_view_layer_holds_keyboard(prev_view) && !wm_view_layer_holds_keyboard(view)) return;

    if(prev_view && view && prev_view == view){
        return;
    }

    wlr_log(WLR_DEBUG, "Updating focus");

    if(prev_view) wm_view_set_activated(prev_view, false);

    /* Safety net: Possibly prev detection does not work (surfaces destroyed, ...). Be sure to not broadcast two focused views to the frontend */
    struct wm_content* content;
    wl_list_for_each(content, &seat->wm_server->wm_contents, link){
        if(!wm_content_is_view(content)) continue;
        struct wm_view* view = wm_cast(wm_view, content);
        if(!view->focused) continue;
        view->focused = false;
        wm_foreign_toplevel_update_state(view);
    }

    if(view || on_lock_screen){
        /* Guard keyboard focus */
        if(view && wm_server_is_locked(seat->wm_server)){
            if(!view->super.lock_enabled) return;
        }

        if(view && view->vtable != &wm_view_layer_vtable) seat->active_window = view->id;
        if(view) wm_view_set_activated(view, true);
        struct wlr_keyboard* keyboard = wlr_seat_get_keyboard(seat->wlr_seat);
        if(keyboard){
            uint32_t keycodes[WLR_KEYBOARD_KEYS_CAP];
            size_t n_keycodes = 0;
            struct wm_keyboard* it;
            wl_list_for_each(it, &seat->wm_keyboards, link){
                if(it->wlr_keyboard == keyboard) n_keycodes = wm_keyboard_get_client_keycodes(it, keycodes);
            }
            wlr_seat_keyboard_notify_enter(seat->wlr_seat, surface, keycodes, n_keycodes, &keyboard->modifiers);
        }else{
            /* No keyboard right now (e.g. unplugged) - still move the focus, otherwise the next one types into the previous surface */
            wlr_seat_keyboard_notify_enter(seat->wlr_seat, surface, NULL, 0, NULL);
        }
    }else{
        seat->active_window = 0;
        wlr_seat_keyboard_clear_focus(seat->wlr_seat);
        wlr_seat_pointer_clear_focus(seat->wlr_seat);
    }
}

void wm_seat_notify_activity(struct wm_seat* seat){
    seat->wm_server->active_msec = wm_now_msec();
    wlr_idle_notifier_v1_notify_activity(seat->wm_server->wlr_idle_notifier, seat->wlr_seat);
}

void wm_seat_dispatch_key(struct wm_seat* seat, struct wlr_keyboard* wlr_keyboard, struct wlr_keyboard_key_event* event){
    if(wm_input_method_handle_key(seat->wm_server->wm_input_method, wlr_keyboard, event)) return;
    wlr_seat_set_keyboard(seat->wlr_seat, wlr_keyboard);
    wlr_seat_keyboard_notify_key(seat->wlr_seat, event->time_msec, event->keycode, event->state);
}

void wm_seat_dispatch_modifiers(struct wm_seat* seat, struct wlr_keyboard* wlr_keyboard){
    if(wm_input_method_handle_modifiers(seat->wm_server->wm_input_method, wlr_keyboard)) return;
    wlr_seat_set_keyboard(seat->wlr_seat, wlr_keyboard);
    wlr_seat_keyboard_notify_modifiers(seat->wlr_seat, &wlr_keyboard->modifiers);
}


bool wm_seat_dispatch_motion(struct wm_seat* seat, double x, double y, uint32_t time_msec){
    if(seat->seatop_down.active){
        double sx = seat->seatop_down.x0 + x*seat->seatop_down.xm;
        double sy = seat->seatop_down.y0 + y*seat->seatop_down.ym;

        wlr_seat_pointer_notify_motion(seat->wlr_seat, time_msec, sx, sy);

        return true;
    }else{
        struct wlr_surface* surface;
        double sx;
        double sy;

        wm_server_surface_at(seat->wm_server, x, y, &surface, &sx, &sy, NULL, NULL);
        if(!surface){
            wlr_seat_pointer_clear_focus(seat->wlr_seat);
            return false;
        }

        if(seat->wm_server->wm_config->focus_follows_mouse){
            /* Automatically focus surface on mouse enter  */
            struct wlr_surface* prev = seat->wlr_seat->pointer_state.focused_surface;
            if(!seat->wm_server->wm_config->focus_on_enter_only || !prev ||
                    wm_server_view_for_surface(seat->wm_server, prev) != wm_server_view_for_surface(seat->wm_server, surface)){
                wm_seat_focus_surface(seat, surface);
            }
        }

        /* Guard mouse focus */
        if(!seat->wm_server->wm_session_lock->active && wm_server_is_locked(seat->wm_server)){
            struct wm_view* view = wm_server_view_for_surface(seat->wm_server, surface);
            if(!view || !view->super.lock_enabled){
                goto Guard;
            }
        }
        wlr_seat_pointer_notify_enter(seat->wlr_seat, surface, sx, sy);

Guard:
        wlr_seat_pointer_notify_motion(seat->wlr_seat, time_msec, sx, sy);

        return true;
    }
}


void wm_seat_dispatch_button(struct wm_seat* seat, struct wlr_pointer_button_event* event){
    struct wlr_surface* surface;
    double sx;
    double sy;
    double scale_x;
    double scale_y;
    wm_server_surface_at(seat->wm_server, seat->wm_cursor->wlr_cursor->x, seat->wm_cursor->wlr_cursor->y, &surface, &sx, &sy, &scale_x, &scale_y);
    wm_seat_focus_surface(seat, surface);

    wlr_seat_pointer_notify_button(seat->wlr_seat, event->time_msec, event->button, event->state);

    if(surface && event->state == WL_POINTER_BUTTON_STATE_PRESSED){
        double x = seat->wm_cursor->wlr_cursor->x;
        double y = seat->wm_cursor->wlr_cursor->y;
        seat->seatop_down.xm = 1. / scale_x;
        seat->seatop_down.ym = 1. / scale_y;
        seat->seatop_down.x0 = sx - x * seat->seatop_down.xm;
        seat->seatop_down.y0 = sy - y * seat->seatop_down.ym;
        seat->seatop_down.active = true;
    }else{
        seat->seatop_down.active = false;
    }
}
void wm_seat_dispatch_axis(struct wm_seat* seat, struct wlr_pointer_axis_event* event){
    struct wlr_surface* surface;
    double sx;
    double sy;
    wm_server_surface_at(seat->wm_server, seat->wm_cursor->wlr_cursor->x, seat->wm_cursor->wlr_cursor->y, &surface, &sx, &sy, NULL, NULL);
    wm_seat_focus_surface(seat, surface);

    wlr_seat_pointer_notify_axis(seat->wlr_seat,
            event->time_msec, event->orientation, event->delta, event->delta_discrete, event->source, event->relative_direction);
}

void wm_seat_kill_seatop(struct wm_seat* seat){
    seat->seatop_down.active = false;
}

void wm_seat_reconfigure(struct wm_seat* seat){
    load_keymap(seat);
    struct wm_keyboard* keyboard;
    wl_list_for_each(keyboard, &seat->wm_keyboards, link){
        wm_keyboard_reconfigure(keyboard);
    }
    struct wm_pointer* pointer;
    wl_list_for_each(pointer, &seat->wm_pointers, link){
        wm_pointer_reconfigure(pointer);
    }
    wm_cursor_reconfigure(seat->wm_cursor);
}
