#ifndef WM_TABLET_H
#define WM_TABLET_H

#include <stdbool.h>
#include <wayland-server.h>

struct wm_seat;
struct wlr_input_device;

/* Graphics tablets: Clients which do not support them get to see a pointer instead */
struct wm_tablet_manager {
    struct wm_seat* wm_seat;
    struct wlr_tablet_manager_v2* wlr_manager;

    struct wl_list tablets; // wm_tablet::link
    struct wl_list pads; // wm_tablet_pad::link

    /* Tip or button has been pressed on a client without support */
    bool emulating_tip;
    bool emulating_button;

    struct wl_listener axis;
    struct wl_listener proximity;
    struct wl_listener tip;
    struct wl_listener button;
};

void wm_tablet_manager_init(struct wm_tablet_manager* manager, struct wm_seat* seat);
void wm_tablet_manager_destroy(struct wm_tablet_manager* manager);

void wm_tablet_manager_add_tablet(struct wm_tablet_manager* manager, struct wlr_input_device* device);
void wm_tablet_manager_add_pad(struct wm_tablet_manager* manager, struct wlr_input_device* device);

typedef void (*wm_tablet_device_iterator_func_t)(struct wlr_input_device* device, void* data);
void wm_tablet_manager_for_each_device(struct wm_tablet_manager* manager, wm_tablet_device_iterator_func_t iterator, void* data);

#endif
