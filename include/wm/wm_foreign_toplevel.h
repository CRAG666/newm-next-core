#ifndef WM_FOREIGN_TOPLEVEL_H
#define WM_FOREIGN_TOPLEVEL_H

#include <stdbool.h>
#include <wayland-server.h>

struct wm_view;
struct wlr_output;
struct wlr_scene;
struct wlr_scene_tree;

/* What taskbars, portals, ... get to know about a mapped view */
struct wm_foreign_toplevel {
    struct wm_view* view;

    struct wlr_foreign_toplevel_handle_v1* wlr_handle;
    struct wlr_ext_foreign_toplevel_handle_v1* ext_handle;

    /* Only exists once somebody has asked to capture the view */
    struct wlr_scene* capture_scene;
    struct wlr_ext_image_capture_source_v1* capture_source;

    struct wl_listener set_title;
    struct wl_listener set_app_id;
    struct wl_listener request_activate;
    struct wl_listener request_close;
    struct wl_listener request_fullscreen;
    struct wl_listener request_maximize;
    struct wl_listener capture_source_destroy;
};

void wm_foreign_toplevel_create(struct wm_view* view, struct wl_signal* set_title, struct wl_signal* set_app_id);
void wm_foreign_toplevel_destroy(struct wm_view* view);

void wm_foreign_toplevel_update_state(struct wm_view* view);
void wm_foreign_toplevel_update_output(struct wm_view* view, struct wlr_output* output, bool enter);

bool wm_foreign_toplevel_is_captured(const struct wm_view* view);
struct wlr_ext_image_capture_source_v1* wm_foreign_toplevel_get_capture_source(struct wm_foreign_toplevel* toplevel);

#endif
