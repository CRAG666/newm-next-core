#pragma once

#include <stdint.h>
#include <wayland-server.h>

struct wm_server;

/* ext-background-effect-v1: Clients tell which part of a surface is to be blurred behind */
struct wm_background_effects {
    struct wm_server* wm_server;
    struct wl_global* global;
    struct wl_list managers; // wl_resource_get_link
    struct wl_list effects; // wm_background_effect::link
    uint32_t capabilities;
};

void wm_background_effects_init(struct wm_background_effects* effects, struct wm_server* server);
void wm_background_effects_destroy(struct wm_background_effects* effects);

/* As configured, and as far as the renderer is able to */
void wm_background_effects_reconfigure(struct wm_background_effects* effects);
/* To where their surfaces are now, prior to a frame */
void wm_background_effects_place(struct wm_background_effects* effects);
