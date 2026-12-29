#pragma once

#include <stdbool.h>
#include <wayland-server.h>
#include <pixman.h>

#include "wm_content.h"
#include "wm_renderer.h"

struct wm_server;

enum wm_composite_type {
    WM_COMPOSITE_BLUR
};

struct wm_composite {
    struct wm_content super;
    struct wl_list link; // wm_server::wm_composites
    enum wm_composite_type type;

    struct {
        int n_params_int;
        int* params_int;
        int n_params_float;
        float* params_float;
    } params;

    /* If limited, only behind this region (in units of their own), whose origin is at x, y of the box */
    struct {
        bool limited;
        pixman_region32_t region;
        double x, y, x_scale, y_scale;
    } within;

    /* Of the output it stays on without moving */
    struct {
        struct wm_output* output;
        struct wlr_box box; // What it is limited to
        struct wm_blur_cache blur;
        pixman_region32_t valid; // Nothing below has changed since
    } cache;
};

void wm_composite_init(struct wm_composite* comp, struct wm_server* server);
void wm_composite_set_type(struct wm_composite* comp, const char* type, int n_params_int, int* params_int, int n_params_float, float* params_float);

void wm_composite_set_within(struct wm_composite* comp, const pixman_region32_t* region, double x, double y, double x_scale, double y_scale);

void wm_composite_restack(struct wm_composite* comp);

/* Damage everything above from which depends on what is below, once for each composite */
void wm_composites_propagate_damage(struct wm_server* server, struct wm_output* output, struct wm_content* from, pixman_region32_t* damage);
/* output is about to be drawn again as a whole, or gone */
void wm_composites_forget(struct wm_server* server, struct wm_output* output);
bool wm_content_is_composite(struct wm_content* content);

struct wm_compose_chain {
    struct wm_compose_chain* lower;
    struct wm_compose_chain* higher;
    struct wm_composite* composite;
    double z_index;
    pixman_region32_t damage;
    pixman_region32_t composite_output;
    pixman_region32_t outdated; // Part of composite_output which is not in the cache
};

struct wm_compose_chain* wm_compose_chain_from_damage(struct wm_server* server, struct wm_output* output, pixman_region32_t* damage);
void wm_compose_chain_apply(struct wm_compose_chain* chain, struct wm_output* output);
/* Whether anything below is needed to blur it */
bool wm_compose_chain_is_outdated(const struct wm_compose_chain* chain);
void wm_compose_chain_free(struct wm_compose_chain* chain);
