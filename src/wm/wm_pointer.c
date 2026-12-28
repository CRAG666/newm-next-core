#define _POSIX_C_SOURCE 200809L

#include <wayland-server.h>
#include <wlr/util/log.h>
#include <wlr/types/wlr_input_device.h>
#include <wlr/backend/libinput.h>
#include <libinput.h>
#include <assert.h>
#include <math.h>
#include "wm/wm_server.h"
#include "wm/wm_config.h"
#include "wm/wm_ipc.h"
#include "wm/wm_pointer.h"
#include "wm/wm_seat.h"

/*
 * Callbacks
 */
static void handle_destroy(struct wl_listener* listener, void* data){
    struct wm_pointer* pointer = wl_container_of(listener, pointer, destroy);
    wm_pointer_destroy(pointer);
}

/*
 * Class implementation
 */
void wm_pointer_init(struct wm_pointer* pointer, struct wm_seat* seat, struct wlr_input_device* input_device){
    pointer->wm_seat = seat;
    pointer->wlr_input_device = input_device;

    wm_pointer_reconfigure(pointer);

    pointer->destroy.notify = handle_destroy;
    wl_signal_add(&pointer->wlr_input_device->events.destroy, &pointer->destroy);
}

void wm_pointer_destroy(struct wm_pointer* pointer){
    wm_ipc_input_event(pointer->wm_seat->wm_server, pointer->wlr_input_device, "removed");
    wl_list_remove(&pointer->destroy.link);
    wl_list_remove(&pointer->link);
}

static bool choose(int own, bool fallback){
    return own < 0 ? fallback : own;
}

void wm_pointer_reconfigure(struct wm_pointer* pointer){
    if(!wlr_input_device_is_libinput(pointer->wlr_input_device)) return;
    struct libinput_device* device = wlr_libinput_get_device_handle(pointer->wlr_input_device);
    const struct wm_config* config = pointer->wm_seat->wm_server->wm_config;
    const struct wm_config_pointer* own = libinput_device_config_tap_get_finger_count(device) > 0 ? &config->touchpad : &config->mouse;

    /* What a device is not able to do is refused */
    libinput_device_config_scroll_set_natural_scroll_enabled(device, choose(own->natural_scroll, config->natural_scroll));
    libinput_device_config_tap_set_enabled(device, choose(own->tap_to_click, config->tap_to_click));
    libinput_device_config_accel_set_profile(device, own->flat_accel < 0 ? libinput_device_config_accel_get_default_profile(device) :
            own->flat_accel ? LIBINPUT_CONFIG_ACCEL_PROFILE_FLAT : LIBINPUT_CONFIG_ACCEL_PROFILE_ADAPTIVE);
    libinput_device_config_accel_set_speed(device, isnan(own->accel_speed) ? libinput_device_config_accel_get_default_speed(device) : own->accel_speed);
    libinput_device_config_middle_emulation_set_enabled(device, choose(own->middle_emulation, libinput_device_config_middle_emulation_get_default_enabled(device)));
    libinput_device_config_dwt_set_enabled(device, choose(own->disable_while_typing, libinput_device_config_dwt_get_default_enabled(device)));
}
