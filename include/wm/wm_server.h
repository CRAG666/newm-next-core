#ifndef WM_SERVER_H
#define WM_SERVER_H

#include <pthread.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <time.h>
#include <wayland-server.h>
#include <wlr/backend.h>
#include <wlr/types/wlr_xdg_shell.h>
#include <wlr/types/wlr_server_decoration.h>
#include <wlr/types/wlr_xdg_decoration_v1.h>
#include <wlr/types/wlr_idle_inhibit_v1.h>
#include <wlr/types/wlr_virtual_keyboard_v1.h>
#include <wlr/types/wlr_virtual_pointer_v1.h>
#include <wlr/types/wlr_layer_shell_v1.h>
#include <wlr/types/wlr_idle_notify_v1.h>
#include <wlr/types/wlr_xdg_activation_v1.h>

struct wm_config;
struct wm_seat;
struct wm_layout;
struct wm_renderer;
struct wm_output;
struct wm_idle_inhibit;
struct wm_protocols;
struct wm_session_lock;
struct wm_input_method;
struct wm_ipc;

struct wm_server{
    struct wm_config* wm_config;

    struct wl_display* wl_display;
    struct wl_event_loop* wl_event_loop;

    struct wlr_backend* wlr_backend;
    struct wlr_backend* wlr_headless_backend;
    struct wlr_session* wlr_session; // NULL if running nested or headless

    struct wlr_allocator* wlr_allocator;

    struct wlr_compositor* wlr_compositor;
    struct wlr_subcompositor* wlr_subcompositor;
    struct wlr_data_device_manager* wlr_data_device_manager;
    struct wlr_xdg_shell* wlr_xdg_shell;
    struct wlr_server_decoration_manager* wlr_server_decoration_manager;
    struct wlr_xdg_decoration_manager_v1* wlr_xdg_decoration_manager;
#ifdef WM_HAS_XWAYLAND
    struct wlr_xwayland* wlr_xwayland;
#endif
    struct wlr_virtual_keyboard_manager_v1* wlr_virtual_keyboard_manager;
    struct wlr_virtual_pointer_manager_v1* wlr_virtual_pointer_manager;
    struct wlr_layer_shell_v1* wlr_layer_shell;
    struct wlr_gamma_control_manager_v1* wlr_gamma_control_manager;
    struct wlr_idle_notifier_v1* wlr_idle_notifier;
    struct wlr_xdg_activation_v1* wlr_xdg_activation;

    struct wm_renderer* wm_renderer;
    struct wm_seat* wm_seat;
    struct wm_layout* wm_layout;
    struct wm_idle_inhibit* wm_idle_inhibit;
    struct wm_protocols* wm_protocols;
    struct wm_background_effects* wm_background_effects;
    struct wm_session_lock* wm_session_lock;
    struct wm_input_method* wm_input_method;
    struct wm_ipc* wm_ipc;

    /* Sorted by z-index (highest first) */
    struct wl_list wm_contents;  // wm_content::link
    struct wl_list wm_composites; // wm_composite::link, the same order

    struct wl_listener new_input;
    struct wl_listener new_virtual_pointer;
    struct wl_listener new_virtual_keyboard;
    struct wl_listener new_output;
    struct wl_listener new_xdg_toplevel;
    struct wl_listener new_layer_surface;
    struct wl_listener new_server_decoration;
    struct wl_listener new_xdg_decoration;
    struct wl_listener new_xwayland_surface;
    struct wl_listener set_gamma;
    struct wl_listener request_activate;
    struct wl_listener session_active;

    struct wl_list wm_backend_listeners; // wm_backend_listener::link

    double lock_perc;

    int constant_damage_mode;
    double changed_msec; // What any of the views shows, or where it is
    double active_msec; // Last input
    bool updating; // The last update has changed something, there are more to come
    struct wl_event_source* callback_timer;

    /* Trims the memory once (almost) nothing is drawn any more, and after the start in any case */
    struct wl_event_source* trim_timer;
    bool trim_pending;
    unsigned int drawn; // Frames since the timer was set
    unsigned int untrimmed; // Times the timer went off since then, 0 before the first one

    /* Requests by wm_server_set_constant_damage_mode, handled by the event loop */
    pthread_t thread; // Running the event loop
    bool in_update;
    struct wl_event_source* update_idle; // Due as soon as everything else is done, NULL if there is none
    int damage_request_fd;
    struct wl_event_source* damage_request_source;
    atomic_int damage_mode_requested; // -1: None
    atomic_bool damage_update_requested;
};

void wm_server_init(struct wm_server* server, struct wm_config* config);
void wm_server_destroy(struct wm_server* server);

void wm_server_surface_at(struct wm_server* server, double at_x, double at_y, 
        struct wlr_surface** result, double* result_sx, double* result_sy, double* result_scale_x, double* result_scale_y);
/* The view it belongs to, and the place there. Not for the lock screen. All but result may be NULL */
struct wm_view* wm_server_view_at(struct wm_server* server, double at_x, double at_y, double* view_x, double* view_y, struct wlr_surface** result,
        double* result_sx, double* result_sy, double* result_scale_x, double* result_scale_y);
struct wm_view* wm_server_view_for_surface(struct wm_server* server, struct wlr_surface* surface);

void wm_server_open_virtual_output(struct wm_server* server, const char* name);
void wm_server_close_virtual_output(struct wm_server* server, const char* name);

/* The only one which may be called from any thread */
void wm_server_set_constant_damage_mode(struct wm_server* server, int mode);
/*
 * Schedule wm_callback_update() after frame present
 */
void wm_server_schedule_update(struct wm_server* server, struct wm_output* from_output);
void wm_server_schedule_update_without_frame(struct wm_server* server, struct wm_output* from_output);

/* To be called after every frame */
void wm_server_note_drawn(struct wm_server* server);

void wm_server_set_locked(struct wm_server* server, double lock_perc);
bool wm_server_is_locked(struct wm_server* server);

void wm_server_printf(FILE* file, struct wm_server* server);

/* Update after new wm_config key-vals where suitable */
void wm_server_reconfigure(struct wm_server* server);

#endif
