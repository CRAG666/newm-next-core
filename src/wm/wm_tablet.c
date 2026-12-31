#define _POSIX_C_SOURCE 200809L

#include <assert.h>
#include <linux/input-event-codes.h>
#include <math.h>
#include <stdlib.h>
#include <libinput.h>
#include <wlr/backend/libinput.h>
#include <wlr/types/wlr_cursor.h>
#include <wlr/types/wlr_pointer.h>
#include <wlr/types/wlr_tablet_pad.h>
#include <wlr/types/wlr_tablet_tool.h>
#include <wlr/types/wlr_tablet_v2.h>

#include "wm/wm_cursor.h"
#include "wm/wm_seat.h"
#include "wm/wm_server.h"
#include "wm/wm_tablet.h"

struct wm_tablet {
    struct wl_list link; // wm_tablet_manager::tablets
    struct wm_tablet_manager* manager;
    struct wlr_input_device* device;
    struct wlr_tablet_v2_tablet* tablet_v2;
    struct wl_listener destroy;
};

struct wm_tablet_tool {
    struct wm_tablet_manager* manager;
    struct wm_tablet* tablet;
    struct wlr_tablet_v2_tablet_tool* tool_v2;
    double tilt_x, tilt_y;
    struct wl_listener set_cursor;
    struct wl_listener destroy;
};

struct wm_tablet_pad {
    struct wl_list link; // wm_tablet_manager::pads
    struct wm_tablet* tablet; // Possibly NULL
    struct wlr_tablet_pad* wlr_pad;
    struct wlr_tablet_v2_tablet_pad* pad_v2;
    struct wlr_surface* focused;

    struct wl_listener button;
    struct wl_listener ring;
    struct wl_listener strip;
    struct wl_listener focused_destroy;
    struct wl_listener destroy;
};

static struct libinput_device_group* get_group(struct wlr_input_device* device){
    return wlr_input_device_is_libinput(device) ? libinput_device_get_device_group(wlr_libinput_get_device_handle(device)) : NULL;
}

static void pad_set_focus(struct wm_tablet_pad* pad, struct wlr_surface* surface){
    if(!pad->tablet || surface == pad->focused) return;

    if(pad->focused){
        wlr_tablet_v2_tablet_pad_notify_leave(pad->pad_v2, pad->focused);
        wl_list_remove(&pad->focused_destroy.link);
        wl_list_init(&pad->focused_destroy.link);
        pad->focused = NULL;
    }
    if(!surface || !wlr_surface_accepts_tablet_v2(surface, pad->tablet->tablet_v2)) return;

    wlr_tablet_v2_tablet_pad_notify_enter(pad->pad_v2, pad->tablet->tablet_v2, surface);
    pad->focused = surface;
    wl_signal_add(&surface->events.destroy, &pad->focused_destroy);
}

static void tool_handle_set_cursor(struct wl_listener* listener, void* data){
    struct wm_tablet_tool* tool = wl_container_of(listener, tool, set_cursor);
    struct wlr_tablet_v2_event_cursor* event = data;
    struct wlr_surface* focused = tool->tool_v2->focused_surface;
    if(!focused || wl_resource_get_client(focused->resource) != event->seat_client->client) return;

    struct wm_cursor* cursor = tool->manager->wm_seat->wm_cursor;
    if(event->surface){
        wm_cursor_set_image_surface(cursor, event->surface, event->hotspot_x, event->hotspot_y);
    }else{
        wm_cursor_set_image(cursor, NULL);
    }
}

static void tool_handle_destroy(struct wl_listener* listener, void* data){
    struct wm_tablet_tool* tool = wl_container_of(listener, tool, destroy);
    struct wlr_tablet_tool* wlr_tool = data;
    wlr_tool->data = NULL;
    wl_list_remove(&tool->set_cursor.link);
    wl_list_remove(&tool->destroy.link);
    free(tool);
}

static struct wm_tablet_tool* get_tool(struct wm_tablet_manager* manager, struct wlr_tablet* wlr_tablet, struct wlr_tablet_tool* wlr_tool){
    struct wm_tablet_tool* tool = wlr_tool->data;
    if(tool){
        /* Possibly replugged, or moved to another one */
        tool->tablet = wlr_tablet->base.data;
        return tool;
    }

    tool = calloc(1, sizeof(struct wm_tablet_tool));
    assert(tool);
    tool->manager = manager;
    tool->tablet = wlr_tablet->base.data;
    tool->tool_v2 = wlr_tablet_tool_create(manager->wlr_manager, manager->wm_seat->wlr_seat, wlr_tool);
    wlr_tool->data = tool;

    tool->set_cursor.notify = tool_handle_set_cursor;
    wl_signal_add(&tool->tool_v2->events.set_cursor, &tool->set_cursor);
    tool->destroy.notify = tool_handle_destroy;
    wl_signal_add(&wlr_tool->events.destroy, &tool->destroy);
    return tool;
}

static struct wlr_surface* surface_at_cursor(struct wm_tablet_manager* manager, double* sx, double* sy){
    struct wlr_cursor* cursor = manager->wm_seat->wm_cursor->wlr_cursor;
    struct wlr_surface* surface;
    wm_server_surface_at(manager->wm_seat->wm_server, cursor->x, cursor->y, &surface, sx, sy, NULL, NULL);
    return surface;
}

static void move(struct wm_tablet_manager* manager, struct wm_tablet_tool* tool, double x, double y, double dx, double dy, uint32_t time_msec){
    wm_cursor_set_typing(manager->wm_seat->wm_cursor, false);
    struct wlr_cursor* cursor = manager->wm_seat->wm_cursor->wlr_cursor;
    enum wlr_tablet_tool_type type = tool->tool_v2->wlr_tool->type;
    if(type == WLR_TABLET_TOOL_TYPE_MOUSE || type == WLR_TABLET_TOOL_TYPE_LENS){
        wlr_cursor_move(cursor, tool->tablet->device, dx, dy);
    }else{
        wlr_cursor_warp_absolute(cursor, tool->tablet->device, x, y);
    }

    double sx, sy;
    struct wlr_surface* surface = surface_at_cursor(manager, &sx, &sy);
    bool accepts = surface && wlr_surface_accepts_tablet_v2(surface, tool->tablet->tablet_v2);
    bool grabbed = wlr_tablet_tool_v2_has_implicit_grab(tool->tool_v2);

    if(!manager->emulating_tip && (accepts || grabbed)){
        if(!grabbed || surface == tool->tool_v2->focused_surface){
            wlr_tablet_v2_tablet_tool_notify_proximity_in(tool->tool_v2, tool->tablet->tablet_v2, surface);
            wlr_tablet_v2_tablet_tool_notify_motion(tool->tool_v2, sx, sy);
        }

        struct wm_tablet_pad* pad;
        wl_list_for_each(pad, &manager->pads, link){
            if(pad->tablet == tool->tablet) pad_set_focus(pad, surface);
        }
    }else{
        wlr_tablet_v2_tablet_tool_notify_proximity_out(tool->tool_v2);
        wm_seat_dispatch_motion(manager->wm_seat, cursor->x, cursor->y, time_msec, true);
        wlr_seat_pointer_notify_frame(manager->wm_seat->wlr_seat);
    }
}

static void emulate_button(struct wm_tablet_manager* manager, uint32_t button, bool pressed, uint32_t time_msec){
    wm_seat_dispatch_button(manager->wm_seat, &(struct wlr_pointer_button_event){
        .time_msec = time_msec, .button = button,
        .state = pressed ? WL_POINTER_BUTTON_STATE_PRESSED : WL_POINTER_BUTTON_STATE_RELEASED });
    wlr_seat_pointer_notify_frame(manager->wm_seat->wlr_seat);
}

static void handle_axis(struct wl_listener* listener, void* data){
    struct wm_tablet_manager* manager = wl_container_of(listener, manager, axis);
    struct wlr_tablet_tool_axis_event* event = data;
    struct wm_tablet_tool* tool = get_tool(manager, event->tablet, event->tool);
    wm_seat_notify_activity(manager->wm_seat);

    uint32_t axes = event->updated_axes;
    if(axes & (WLR_TABLET_TOOL_AXIS_X | WLR_TABLET_TOOL_AXIS_Y)){
        move(manager, tool, axes & WLR_TABLET_TOOL_AXIS_X ? event->x : NAN, axes & WLR_TABLET_TOOL_AXIS_Y ? event->y : NAN,
                event->dx, event->dy, event->time_msec);
    }
    if(axes & WLR_TABLET_TOOL_AXIS_PRESSURE) wlr_tablet_v2_tablet_tool_notify_pressure(tool->tool_v2, event->pressure);
    if(axes & WLR_TABLET_TOOL_AXIS_DISTANCE) wlr_tablet_v2_tablet_tool_notify_distance(tool->tool_v2, event->distance);
    if(axes & WLR_TABLET_TOOL_AXIS_ROTATION) wlr_tablet_v2_tablet_tool_notify_rotation(tool->tool_v2, event->rotation);
    if(axes & WLR_TABLET_TOOL_AXIS_SLIDER) wlr_tablet_v2_tablet_tool_notify_slider(tool->tool_v2, event->slider);
    if(axes & WLR_TABLET_TOOL_AXIS_WHEEL) wlr_tablet_v2_tablet_tool_notify_wheel(tool->tool_v2, event->wheel_delta, 0);
    if(axes & WLR_TABLET_TOOL_AXIS_TILT_X) tool->tilt_x = event->tilt_x;
    if(axes & WLR_TABLET_TOOL_AXIS_TILT_Y) tool->tilt_y = event->tilt_y;
    if(axes & (WLR_TABLET_TOOL_AXIS_TILT_X | WLR_TABLET_TOOL_AXIS_TILT_Y)){
        wlr_tablet_v2_tablet_tool_notify_tilt(tool->tool_v2, tool->tilt_x, tool->tilt_y);
    }
}

static void handle_proximity(struct wl_listener* listener, void* data){
    struct wm_tablet_manager* manager = wl_container_of(listener, manager, proximity);
    struct wlr_tablet_tool_proximity_event* event = data;
    struct wm_tablet_tool* tool = get_tool(manager, event->tablet, event->tool);
    wm_seat_notify_activity(manager->wm_seat);

    if(event->state == WLR_TABLET_TOOL_PROXIMITY_OUT){
        wlr_tablet_v2_tablet_tool_notify_proximity_out(tool->tool_v2);
        return;
    }
    move(manager, tool, event->x, event->y, 0., 0., event->time_msec);
}

static void handle_tip(struct wl_listener* listener, void* data){
    struct wm_tablet_manager* manager = wl_container_of(listener, manager, tip);
    struct wlr_tablet_tool_tip_event* event = data;
    struct wm_tablet_tool* tool = get_tool(manager, event->tablet, event->tool);
    wm_seat_notify_activity(manager->wm_seat);

    if(event->state == WLR_TABLET_TOOL_TIP_UP){
        if(manager->emulating_tip){
            manager->emulating_tip = false;
            emulate_button(manager, BTN_LEFT, false, event->time_msec);
        }else{
            wlr_tablet_v2_tablet_tool_notify_up(tool->tool_v2);
        }
        return;
    }

    double sx, sy;
    struct wlr_surface* surface = surface_at_cursor(manager, &sx, &sy);
    if(surface && wlr_surface_accepts_tablet_v2(surface, tool->tablet->tablet_v2)){
        wm_seat_focus_surface(manager->wm_seat, surface);
        wlr_tablet_v2_tablet_tool_notify_down(tool->tool_v2);
        wlr_tablet_tool_v2_start_implicit_grab(tool->tool_v2);
    }else{
        manager->emulating_tip = true;
        emulate_button(manager, BTN_LEFT, true, event->time_msec);
    }
}

static void handle_button(struct wl_listener* listener, void* data){
    struct wm_tablet_manager* manager = wl_container_of(listener, manager, button);
    struct wlr_tablet_tool_button_event* event = data;
    struct wm_tablet_tool* tool = get_tool(manager, event->tablet, event->tool);
    wm_seat_notify_activity(manager->wm_seat);

    bool pressed = event->state == WLR_BUTTON_PRESSED;
    bool emulate = manager->emulating_button;
    if(pressed && !emulate){
        double sx, sy;
        struct wlr_surface* surface = surface_at_cursor(manager, &sx, &sy);
        emulate = !surface || !wlr_surface_accepts_tablet_v2(surface, tool->tablet->tablet_v2);
    }

    if(emulate){
        if(pressed != manager->emulating_button) emulate_button(manager, BTN_RIGHT, pressed, event->time_msec);
        manager->emulating_button = pressed;
    }else{
        wlr_tablet_v2_tablet_tool_notify_button(tool->tool_v2, event->button, (enum zwp_tablet_pad_v2_button_state)event->state);
    }
}

static void tablet_handle_destroy(struct wl_listener* listener, void* data){
    struct wm_tablet* tablet = wl_container_of(listener, tablet, destroy);
    struct wm_tablet_pad* pad;
    wl_list_for_each(pad, &tablet->manager->pads, link){
        if(pad->tablet != tablet) continue;
        pad_set_focus(pad, NULL);
        pad->tablet = NULL;
    }
    wl_list_remove(&tablet->link);
    wl_list_remove(&tablet->destroy.link);
    free(tablet);
}

static void pad_handle_button(struct wl_listener* listener, void* data){
    struct wm_tablet_pad* pad = wl_container_of(listener, pad, button);
    struct wlr_tablet_pad_button_event* event = data;
    if(!pad->focused) return;
    wlr_tablet_v2_tablet_pad_notify_mode(pad->pad_v2, event->group, event->mode, event->time_msec);
    wlr_tablet_v2_tablet_pad_notify_button(pad->pad_v2, event->button, event->time_msec, (enum zwp_tablet_pad_v2_button_state)event->state);
}

static void pad_handle_ring(struct wl_listener* listener, void* data){
    struct wm_tablet_pad* pad = wl_container_of(listener, pad, ring);
    struct wlr_tablet_pad_ring_event* event = data;
    if(!pad->focused) return;
    wlr_tablet_v2_tablet_pad_notify_ring(pad->pad_v2, event->ring, event->position,
            event->source == WLR_TABLET_PAD_RING_SOURCE_FINGER, event->time_msec);
}

static void pad_handle_strip(struct wl_listener* listener, void* data){
    struct wm_tablet_pad* pad = wl_container_of(listener, pad, strip);
    struct wlr_tablet_pad_strip_event* event = data;
    if(!pad->focused) return;
    wlr_tablet_v2_tablet_pad_notify_strip(pad->pad_v2, event->strip, event->position,
            event->source == WLR_TABLET_PAD_STRIP_SOURCE_FINGER, event->time_msec);
}

static void pad_handle_focused_destroy(struct wl_listener* listener, void* data){
    struct wm_tablet_pad* pad = wl_container_of(listener, pad, focused_destroy);
    wl_list_remove(&pad->focused_destroy.link);
    wl_list_init(&pad->focused_destroy.link);
    pad->focused = NULL;
}

static void pad_handle_destroy(struct wl_listener* listener, void* data){
    struct wm_tablet_pad* pad = wl_container_of(listener, pad, destroy);
    wl_list_remove(&pad->link);
    wl_list_remove(&pad->button.link);
    wl_list_remove(&pad->ring.link);
    wl_list_remove(&pad->strip.link);
    wl_list_remove(&pad->focused_destroy.link);
    wl_list_remove(&pad->destroy.link);
    free(pad);
}

void wm_tablet_manager_add_tablet(struct wm_tablet_manager* manager, struct wlr_input_device* device){
    struct wm_tablet* tablet = calloc(1, sizeof(struct wm_tablet));
    assert(tablet);
    tablet->manager = manager;
    tablet->device = device;
    tablet->tablet_v2 = wlr_tablet_create(manager->wlr_manager, manager->wm_seat->wlr_seat, device);
    device->data = tablet;
    wl_list_insert(&manager->tablets, &tablet->link);
    tablet->destroy.notify = tablet_handle_destroy;
    wl_signal_add(&device->events.destroy, &tablet->destroy);

    wlr_cursor_attach_input_device(manager->wm_seat->wm_cursor->wlr_cursor, device);

    struct wm_tablet_pad* pad;
    wl_list_for_each(pad, &manager->pads, link){
        if(!pad->tablet && get_group(device) && get_group(&pad->wlr_pad->base) == get_group(device)) pad->tablet = tablet;
    }
}

void wm_tablet_manager_add_pad(struct wm_tablet_manager* manager, struct wlr_input_device* device){
    struct wm_tablet_pad* pad = calloc(1, sizeof(struct wm_tablet_pad));
    assert(pad);
    pad->wlr_pad = wlr_tablet_pad_from_input_device(device);
    pad->pad_v2 = wlr_tablet_pad_create(manager->wlr_manager, manager->wm_seat->wlr_seat, device);
    wl_list_insert(&manager->pads, &pad->link);

    pad->button.notify = pad_handle_button;
    wl_signal_add(&pad->wlr_pad->events.button, &pad->button);
    pad->ring.notify = pad_handle_ring;
    wl_signal_add(&pad->wlr_pad->events.ring, &pad->ring);
    pad->strip.notify = pad_handle_strip;
    wl_signal_add(&pad->wlr_pad->events.strip, &pad->strip);
    pad->focused_destroy.notify = pad_handle_focused_destroy;
    wl_list_init(&pad->focused_destroy.link);
    pad->destroy.notify = pad_handle_destroy;
    wl_signal_add(&device->events.destroy, &pad->destroy);

    struct wm_tablet* tablet;
    wl_list_for_each(tablet, &manager->tablets, link){
        if(get_group(device) && get_group(tablet->device) == get_group(device)) pad->tablet = tablet;
    }
}

void wm_tablet_manager_init(struct wm_tablet_manager* manager, struct wm_seat* seat){
    manager->wm_seat = seat;
    manager->wlr_manager = wlr_tablet_v2_create(seat->wm_server->wl_display);
    assert(manager->wlr_manager);
    wl_list_init(&manager->tablets);
    wl_list_init(&manager->pads);

    struct wlr_cursor* cursor = seat->wm_cursor->wlr_cursor;
    manager->axis.notify = handle_axis;
    wl_signal_add(&cursor->events.tablet_tool_axis, &manager->axis);
    manager->proximity.notify = handle_proximity;
    wl_signal_add(&cursor->events.tablet_tool_proximity, &manager->proximity);
    manager->tip.notify = handle_tip;
    wl_signal_add(&cursor->events.tablet_tool_tip, &manager->tip);
    manager->button.notify = handle_button;
    wl_signal_add(&cursor->events.tablet_tool_button, &manager->button);
}

void wm_tablet_manager_destroy(struct wm_tablet_manager* manager){
    wl_list_remove(&manager->axis.link);
    wl_list_remove(&manager->proximity.link);
    wl_list_remove(&manager->tip.link);
    wl_list_remove(&manager->button.link);
}

void wm_tablet_manager_for_each_device(struct wm_tablet_manager* manager, wm_tablet_device_iterator_func_t iterator, void* data){
    struct wm_tablet* tablet;
    wl_list_for_each(tablet, &manager->tablets, link) iterator(tablet->device, data);
    struct wm_tablet_pad* pad;
    wl_list_for_each(pad, &manager->pads, link) iterator(&pad->wlr_pad->base, data);
}
