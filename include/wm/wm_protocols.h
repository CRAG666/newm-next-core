#ifndef WM_PROTOCOLS_H
#define WM_PROTOCOLS_H

#include <stdbool.h>
#include <wayland-server.h>

#define WM_PRIVILEGED_GLOBALS_MAX 32

struct wm_server;
struct wlr_output;
struct wlr_seat;
struct wlr_surface;
struct wlr_output_state;

/* Protocols which need little more than being announced */
struct wm_protocols {
    struct wm_server* wm_server;

    struct wlr_foreign_toplevel_manager_v1* foreign_toplevel_manager;
    struct wlr_ext_foreign_toplevel_list_v1* foreign_toplevel_list;
    struct wlr_output_manager_v1* output_manager;
    struct wlr_output_power_manager_v1* output_power_manager;
    struct wlr_keyboard_shortcuts_inhibit_manager_v1* shortcuts_inhibit_manager;
    struct wlr_security_context_manager_v1* security_context_manager;
    struct wlr_tearing_control_manager_v1* tearing_control_manager;
    struct wlr_drm_lease_v1_manager* drm_lease_manager; // NULL without DRM

    /* Not available to sandboxed clients */
    const struct wl_global* privileged[WM_PRIVILEGED_GLOBALS_MAX];
    size_t n_privileged;

    struct wl_listener toplevel_capture_request;
    struct wl_listener output_manager_apply;
    struct wl_listener output_manager_test;
    struct wl_listener output_power_set_mode;
    struct wl_listener new_shortcuts_inhibitor;
    struct wl_listener drm_lease_request;
};

void wm_protocols_init(struct wm_protocols* protocols, struct wm_server* server);
void wm_protocols_destroy(struct wm_protocols* protocols);
void wm_protocols_add_privileged(struct wm_protocols* protocols, const struct wl_global* global);

/* Returns true if the output is not to be used as part of the desktop, e.g. VR headsets */
bool wm_protocols_lease_output(struct wm_protocols* protocols, struct wlr_output* output);
void wm_protocols_layout_change(struct wm_protocols* protocols);
bool wm_protocols_shortcuts_inhibited(struct wm_protocols* protocols, struct wlr_seat* seat);
bool wm_protocols_wants_tearing(struct wm_protocols* protocols, struct wlr_surface* surface);

#endif
