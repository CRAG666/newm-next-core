#pragma once

#include <stdbool.h>
#include <wayland-server.h>
#include <wlr/types/wlr_output.h>

#include "wm/wm_renderer.h"

#define WM_CONFIG_POS_MIN -1000000
#define WM_CONFIG_STRLEN 100
#define WM_OUTPUT_STRLEN 256

struct wm_server;

struct wm_config_output {
    struct wl_list link; // wm_config::outputs

    char name[WM_OUTPUT_STRLEN]; // See wm_config_names_output
    double scale;

    /* Unit: pixels */
    int width;
    int height;

    /* Refresh rate in mHz */
    int mHz;

    /* Unit: Logical pixels, > WM_CONFIG_POS_MIN */
    int pos_x;
    int pos_y;

    enum wl_output_transform transform;

    /* Turned off, unless there is no other one */
    bool disabled;

    /* If it is able to */
    bool adaptive_sync;

    /* Draw as late as possible instead of right after the last frame */
    bool low_latency;

    /* Clients draw larger by this factor, scaled down it is smoother. 0 is the same as 1 */
    double supersample;

    /* Color profile, empty for sRGB */
    char icc[WM_OUTPUT_STRLEN];
};

/* What is not set (NAN, -1) is up to the device */
struct wm_config_pointer {
    int flat_accel; // Or adaptive
    double accel_speed; // -1 .. 1
    int natural_scroll;
    int tap_to_click;
    int middle_emulation;
    int disable_while_typing;
};

struct wm_config {
    /* Excluded from runtime update */
    bool enable_xwayland;
    int callback_frequency;

    char xkb_model[WM_CONFIG_STRLEN];
    char xkb_layout[WM_CONFIG_STRLEN];
    char xkb_variant[WM_CONFIG_STRLEN];
    char xkb_options[WM_CONFIG_STRLEN];
    int repeat_rate; // Per second
    int repeat_delay; // ms

    char texture_shaders[WM_CONFIG_STRLEN];
    char renderer_mode[WM_CONFIG_STRLEN];

    struct wl_list outputs;

    char *xcursor_theme;
    int xcursor_size;

    int focus_follows_mouse;
    /* Focus only if the pointer moves to another view, not with every movement. Leaves focus set by other means alone */
    bool focus_on_enter_only;

    /* Seconds to blend from the old to the new contents of a view resized during an animation, 0 to disable */
    double resize_blend_time;

    /* Behind what clients ask for, see wm_background_effect. 0 for none */
    int blur_radius, blur_passes;

    int constrain_popups_to_toplevel;

    int encourage_csd;

    bool tap_to_click;
    bool natural_scroll;
    struct wm_config_pointer mouse, touchpad; // Prior to the two above

    bool hide_cursor_while_typing;

    bool debug;
};

void wm_config_init_default(struct wm_config *config);
void wm_config_reset_default(struct wm_config* config);
void wm_config_reconfigure(struct wm_config* config, struct wm_server* server);
void wm_config_set_xcursor_theme(struct wm_config* config, const char* xcursor_theme);
void wm_config_set_xcursor_size(struct wm_config* config, int xcursor_size);

/* "<make> <model> <serial>", with "Unknown" for whatever is not known. The same as in sway */
void wm_config_describe_output(char description[static WM_OUTPUT_STRLEN], const struct wlr_output* output);
/* The connector, the description, or "*" for all of them */
bool wm_config_names_output(const char* name, const char* connector, const char* description);
/* Prior to those added before */
struct wm_config_output* wm_config_add_output(struct wm_config* config, const struct wm_config_output* output);
struct wm_config_output* wm_config_find_output(struct wm_config* config, const char* connector, const char* description);
/* To change just this one until the configuration is reloaded: The one of its connector, possibly a new one */
struct wm_config_output* wm_config_own_output(struct wm_config* config, const struct wlr_output* output);

/* <width>x<height>[@<rate>[Hz]] */
bool wm_config_parse_mode(const char* text, struct wm_config_output* output);

void wm_config_destroy(struct wm_config *config);

enum wm_renderer_mode wm_config_get_renderer_mode(struct wm_config* config);

