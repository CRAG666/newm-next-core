#ifndef WM_WIDGET_H
#define WM_WIDGET_H

#include <stdbool.h>
#include <wayland-server.h>
#include <wlr/render/wlr_texture.h>

#include "wm_content.h"

struct wm_server;

/* Pixels, possibly of several widgets */
struct wm_image {
    struct wlr_texture* wlr_texture;
    bool opaque;
    size_t n_users;
};

/* NULL if the renderer cannot show it, otherwise to be released by the caller as well */
struct wm_image* wm_image_create(struct wm_server* server, uint32_t format, uint32_t stride, uint32_t width, uint32_t height, const void* data);
void wm_image_release(struct wm_image* image); // Possibly NULL

struct wm_widget {
    struct wm_content super;

    /*
     * Widgets are fixed to one output - only for comparison; don't dereference
     */
    struct wm_output* wm_output;

    /* Either image needs to be set, or primitive */
    struct wm_image* image;
    struct {
        char* name;
        int n_params_int;
        int* params_int;
        int n_params_float;
        float* params_float;
    } primitive;
    float angle_at_rest; // Of a border which turns, see wm_output_render_to. NAN if there is none
};

void wm_widget_init(struct wm_widget* widget, struct wm_server* server);

void wm_widget_set_pixels(struct wm_widget* widget, uint32_t format, uint32_t stride, uint32_t width, uint32_t height, const void* data);

void wm_widget_set_image(struct wm_widget* widget, struct wm_image* image);

void wm_widget_set_primitive(struct wm_widget* widget, char* name, int n_params_int, int* params_int, int n_params_float, float* params_float);

#endif
