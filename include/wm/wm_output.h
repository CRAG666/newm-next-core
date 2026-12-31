#ifndef WM_OUTPUT_H
#define WM_OUTPUT_H

#include <wayland-server.h>
#include <wlr/types/wlr_output.h>
#include <wlr/types/wlr_damage_ring.h>

#include "wm/wm_config.h"
#include "wm/wm_late.h"

struct wm_layout;
struct wm_renderer_buffers;

struct wm_output {
    struct wm_server* wm_server;
    struct wm_layout* wm_layout;
    struct wl_list link; // wm_layout::wm_outputs

    int layout_x; // Duplicated from wlr_output_layout
    int layout_y; // Duplicated from wlr_output_layout

    int key; // Unique key in a layout - update on layout change, -1 before the first one

    /* As of the last layout change (as well as layout_x, layout_y) */
    int layout_width;
    int layout_height;
    float layout_scale;

    char description[WM_OUTPUT_STRLEN]; // See wm_config_describe_output
    char* paused_name; // See wm_layout::wm_outputs_paused
    bool disabled; // See wm_layout::wm_outputs_disabled

    struct wlr_output* wlr_output;
    struct wlr_damage_ring wlr_damage_ring; // In buffer-local coordinates

    struct wl_listener destroy;
    struct wl_listener commit;
    struct wl_listener present;
    struct wl_listener frame;
    struct wl_listener damage;
    struct wl_listener needs_frame;
    struct wl_listener request_state;

    /* Gamma table needs to be applied with next frame */
    bool gamma_changed;

    /* Schedules another frame after a failed one */
    struct wl_event_source* retry_timer;

    bool at_rest; // See wm_output_render_to
    bool expecting_frame;
    struct timespec last_frame;

    double supersample; // See wm_config_output

    /* The buffer of a client is displayed as it is, there is nothing to be drawn. Surfaces are only for comparison, might not exist anymore */
    struct {
        bool active;
        const struct wlr_surface* surface;
        uint32_t seq;
        const struct wlr_surface* refused; // The display is not able to
        struct timespec refused_at;
    } scanout;

    char icc[WM_OUTPUT_STRLEN]; // The profile which is loaded

    /* See wm_config_output::low_latency */
    struct wm_late late;
    bool low_latency;
    struct wl_event_source* late_timer;
    bool late_waiting; // To draw the next frame
    int late_fence; // Signalled once the last one is drawn, -1 if there is none
    double late_begun; // When drawing it began, in ms
    bool tearing; // The last one did not wait to be displayed

#ifdef WM_CUSTOM_RENDERER
    struct wm_renderer_buffers* renderer_buffers;
    unsigned int lut; // Texture, see wm_renderer_load_icc
#endif
};

/* Expects output to be zeroed, or the instance of a paused output (see wm_layout) */
bool wm_output_init(struct wm_output* output, struct wm_server* server, struct wm_layout* layout, struct wlr_output* out);
void wm_output_destroy(struct wm_output* output);

void wm_output_reconfigure(struct wm_output* output);

/* Rates are displayed rounded, and nobody knows them by heart: The closest, or the highest one if there is none given */
struct wlr_output_mode* wm_output_find_mode(struct wlr_output* output, const struct wm_config_output* config);

/* By the size of its pixels, physical one in mm. Logical sizes are whole numbers if possible */
double wm_output_automatic_scale(int width, int height, int physical_width, int physical_height);

/* What clients are supposed to draw for */
double wm_output_client_scale(const struct wm_output* output);

/* Tells the views which can be seen on it, not those which are covered */
void wm_output_find_in_sight(struct wm_output* output);

/* What would be displayed now, as large as the output. at_rest: Borders which turn all the time do not */
bool wm_output_render_to(struct wm_output* output, struct wlr_buffer* buffer, bool at_rest);

/* Turn the panel off or on, the output stays part of the layout */
void wm_output_set_power(struct wm_output* output, bool on);

/* Add damage and schedule a frame - region is in (transformed) output coordinates */
/* False if it is out of sight */
bool wm_output_damage(struct wm_output* output, const pixman_region32_t* region);
void wm_output_damage_whole(struct wm_output* output);


/*
 * Override name of next output to be initialised
 * Necessary, as wlroots provides no way of naming
 * headless outputs
 */
void wm_output_override_name(const char* name);


#endif
