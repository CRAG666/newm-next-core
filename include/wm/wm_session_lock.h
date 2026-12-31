#ifndef WM_SESSION_LOCK_H
#define WM_SESSION_LOCK_H

#include <stdbool.h>
#include <stdint.h>
#include <time.h>
#include <pixman.h>
#include <wayland-server.h>

struct wm_server;
struct wm_output;
struct wm_view;
struct wlr_surface;

/*
 * ext-session-lock-v1: While active nothing but the surfaces of the lock client is displayed or gets any input.
 * If the client dies the session stays locked, until another one takes over.
 */
struct wm_session_lock {
    struct wm_server* wm_server;
    struct wlr_session_lock_manager_v1* manager;

    bool active;
    struct wlr_session_lock_v1* lock; // NULL if the client is gone
    struct wl_list surfaces; // wm_session_lock_surface::link
    uint64_t window_before; // wm_view::id, 0 for none

    struct wl_listener new_lock;
    struct wl_listener new_surface;
    struct wl_listener unlock;
    struct wl_listener destroy;
};

void wm_session_lock_init(struct wm_session_lock* lock, struct wm_server* server);
void wm_session_lock_destroy(struct wm_session_lock* lock);

void wm_session_lock_render(struct wm_session_lock* lock, struct wm_output* output, pixman_region32_t* damage, struct timespec now);
void wm_session_lock_layout_change(struct wm_session_lock* lock);

bool wm_session_lock_owns(struct wm_session_lock* lock, struct wlr_surface* surface);
struct wlr_surface* wm_session_lock_surface_at(struct wm_session_lock* lock, double x, double y, double* sx, double* sy);

#endif
