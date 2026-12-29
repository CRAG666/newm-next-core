#define _POSIX_C_SOURCE 200809L

#include <math.h>
#include <stdlib.h>
#include <wlr/types/wlr_compositor.h>
#include <wlr/util/addon.h>

#include "ext-background-effect-v1-protocol.h"
#include "wm/wm_background_effect.h"
#include "wm/wm_composite.h"
#include "wm/wm_config.h"
#include "wm/wm_layout.h"
#include "wm/wm_output.h"
#include "wm/wm_renderer.h"
#include "wm/wm_server.h"
#include "wm/wm_util.h"
#include "wm/wm_view.h"

#define VERSION 1

struct effect_state {
    pixman_region32_t region; // Of the surface
};

/* Lives as long as the surface: Without a resource it is only up to the next commit */
struct wm_background_effect {
    struct wm_background_effects* effects;
    struct wl_list link; // wm_background_effects::effects
    struct wl_resource* resource; // Possibly NULL
    struct wlr_addon addon;
    struct wlr_surface_synced synced;
    struct effect_state pending, current;
    struct wm_composite composite;
    bool placed;
};

static void init_state(void* state){
    pixman_region32_init(&((struct effect_state*)state)->region);
}

static void finish_state(void* state){
    pixman_region32_fini(&((struct effect_state*)state)->region);
}

static void move_state(void* to, void* from){
    pixman_region32_copy(&((struct effect_state*)to)->region, &((struct effect_state*)from)->region);
}

/* Not every client draws something new along with it */
static void handle_commit(struct wlr_surface_synced* synced){
    struct wm_background_effect* effect = wl_container_of(synced, effect, synced);
    if(!pixman_region32_not_empty(&effect->current.region) && !pixman_region32_not_empty(&effect->composite.within.region)) return;
    struct wm_output* output;
    wl_list_for_each(output, &effect->effects->wm_server->wm_layout->wm_outputs, link) wlr_output_schedule_frame(output->wlr_output);
}

static const struct wlr_surface_synced_impl synced_impl = {
    .state_size = sizeof(struct effect_state),
    .init_state = init_state,
    .finish_state = finish_state,
    .move_state = move_state,
    .commit = handle_commit
};

static void handle_surface_destroy(struct wlr_addon* addon){
    struct wm_background_effect* effect = wl_container_of(addon, effect, addon);
    if(effect->resource) wl_resource_set_user_data(effect->resource, NULL);
    wlr_surface_synced_finish(&effect->synced);
    wlr_addon_finish(&effect->addon);
    wl_list_remove(&effect->link);
    wm_content_destroy(&effect->composite.super);
    free(effect);
}

static const struct wlr_addon_interface addon_impl = { .name = "ext_background_effect_surface_v1", .destroy = handle_surface_destroy };

static struct wm_background_effect* find_effect(struct wlr_surface* surface){
    struct wlr_addon* addon = wlr_addon_find(&surface->addons, NULL, &addon_impl);
    struct wm_background_effect* effect = addon ? wl_container_of(addon, effect, addon) : NULL;
    return effect;
}

static void handle_destroy(struct wl_client* client, struct wl_resource* resource){
    wl_resource_destroy(resource);
}

static void set_blur_region(struct wl_client* client, struct wl_resource* resource, struct wl_resource* region){
    struct wm_background_effect* effect = wl_resource_get_user_data(resource);
    if(!effect){
        wl_resource_post_error(resource, EXT_BACKGROUND_EFFECT_SURFACE_V1_ERROR_SURFACE_DESTROYED, "The surface has been destroyed");
        return;
    }
    if(region) pixman_region32_copy(&effect->pending.region, wlr_region_from_resource(region));
    else pixman_region32_clear(&effect->pending.region);
}

static const struct ext_background_effect_surface_v1_interface effect_impl = { .destroy = handle_destroy, .set_blur_region = set_blur_region };

static void handle_effect_destroy(struct wl_resource* resource){
    struct wm_background_effect* effect = wl_resource_get_user_data(resource);
    if(!effect) return;
    effect->resource = NULL;
    pixman_region32_clear(&effect->pending.region);
}

static void configure_blur(struct wm_background_effect* effect){
    const struct wm_config* config = effect->effects->wm_server->wm_config;
    int* params = malloc(2 * sizeof(int));
    if(!params) abort();
    params[0] = config->blur_radius;
    params[1] = config->blur_passes;
    wm_composite_set_type(&effect->composite, "blur", 2, params, 0, NULL);
}

static struct wm_background_effect* create_effect(struct wm_background_effects* effects, struct wlr_surface* surface){
    struct wm_background_effect* effect = calloc(1, sizeof(struct wm_background_effect));
    if(!effect) return NULL;
    if(!wlr_surface_synced_init(&effect->synced, surface, &synced_impl, &effect->pending, &effect->current)){
        free(effect);
        return NULL;
    }
    effect->effects = effects;
    wlr_addon_init(&effect->addon, &surface->addons, NULL, &addon_impl);
    wl_list_insert(&effects->effects, &effect->link);
    wm_composite_init(&effect->composite, effects->wm_server);
    effect->composite.within.limited = true;
    configure_blur(effect);
    return effect;
}

static void get_background_effect(struct wl_client* client, struct wl_resource* manager, uint32_t id, struct wl_resource* surface_resource){
    struct wlr_surface* surface = wlr_surface_from_resource(surface_resource);
    struct wm_background_effect* effect = find_effect(surface);
    if(effect && effect->resource){
        wl_resource_post_error(manager, EXT_BACKGROUND_EFFECT_MANAGER_V1_ERROR_BACKGROUND_EFFECT_EXISTS, "The surface already has a background effect");
        return;
    }
    if(!effect) effect = create_effect(wl_resource_get_user_data(manager), surface);
    struct wl_resource* resource = effect ? wl_resource_create(client, &ext_background_effect_surface_v1_interface, wl_resource_get_version(manager), id) : NULL;
    if(!resource){
        wl_resource_post_no_memory(manager);
        return;
    }
    effect->resource = resource;
    wl_resource_set_implementation(resource, &effect_impl, effect, handle_effect_destroy);
}

static const struct ext_background_effect_manager_v1_interface manager_impl = { .destroy = handle_destroy, .get_background_effect = get_background_effect };

static void handle_manager_destroy(struct wl_resource* resource){
    wl_list_remove(wl_resource_get_link(resource));
}

static void bind(struct wl_client* client, void* data, uint32_t version, uint32_t id){
    struct wm_background_effects* effects = data;
    struct wl_resource* resource = wl_resource_create(client, &ext_background_effect_manager_v1_interface, version, id);
    if(!resource){
        wl_client_post_no_memory(client);
        return;
    }
    wl_resource_set_implementation(resource, &manager_impl, effects, handle_manager_destroy);
    wl_list_insert(&effects->managers, wl_resource_get_link(resource));
    ext_background_effect_manager_v1_send_capabilities(resource, effects->capabilities);
}

static uint32_t find_capabilities(const struct wm_server* server){
    bool blur = server->wm_renderer->mode == WM_RENDERER_CUSTOM && server->wm_config->blur_radius > 0 && server->wm_config->blur_passes > 0;
    return blur ? EXT_BACKGROUND_EFFECT_MANAGER_V1_CAPABILITY_BLUR : 0;
}

void wm_background_effects_init(struct wm_background_effects* effects, struct wm_server* server){
    effects->wm_server = server;
    wl_list_init(&effects->managers);
    wl_list_init(&effects->effects);
    effects->capabilities = find_capabilities(server);
    effects->global = wl_global_create(server->wl_display, &ext_background_effect_manager_v1_interface, VERSION, effects, bind);
    if(!effects->global) abort();
}

void wm_background_effects_destroy(struct wm_background_effects* effects){
    wl_global_destroy(effects->global);
}

void wm_background_effects_reconfigure(struct wm_background_effects* effects){
    struct wm_background_effect* effect;
    wl_list_for_each(effect, &effects->effects, link) configure_blur(effect);

    uint32_t capabilities = find_capabilities(effects->wm_server);
    if(capabilities == effects->capabilities) return;
    effects->capabilities = capabilities;
    struct wl_resource* manager;
    wl_resource_for_each(manager, &effects->managers) ext_background_effect_manager_v1_send_capabilities(manager, capabilities);
}

struct placement {
    struct wm_view* view;
    double x_scale, y_scale;
};

static void place(struct wlr_surface* surface, int sx, int sy, bool constrained, void* data){
    const struct placement* placement = data;
    struct wm_background_effect* effect = find_effect(surface);
    if(!effect || !pixman_region32_not_empty(&effect->current.region) || !wlr_surface_has_buffer(surface)) return;

    struct wm_content* view = &placement->view->super, *content = &effect->composite.super;
    double x = view->display_x + sx * placement->x_scale, y = view->display_y + sy * placement->y_scale;
    struct wlr_fbox box = { x, y, surface->current.width * placement->x_scale, surface->current.height * placement->y_scale };
    double radius = constrained ? wm_content_get_corner_radius(view) : 0.;
    if(constrained){
        /* Rounded corners are those of the window, not the ones of its shadow */
        double mask_x, mask_y, mask_w, mask_h;
        wm_content_get_mask(view, &mask_x, &mask_y, &mask_w, &mask_h);
        struct wlr_fbox mask = { view->display_x + mask_x, view->display_y + mask_y, mask_w, mask_h };
        if(radius > 0.){
            box = mask;
        }else{
            double right = fmin(box.x + box.width, mask.x + mask.width), bottom = fmin(box.y + box.height, mask.y + mask.height);
            box.x = fmax(box.x, mask.x);
            box.y = fmax(box.y, mask.y);
            box.width = fmax(0., right - box.x);
            box.height = fmax(0., bottom - box.y);
        }
    }

    pixman_region32_t region;
    pixman_region32_init(&region);
    pixman_region32_intersect_rect(&region, &effect->current.region, 0, 0, surface->current.width, surface->current.height);
    wm_composite_set_within(&effect->composite, &region, x - box.x, y - box.y, placement->x_scale, placement->y_scale);
    pixman_region32_fini(&region);

    wm_content_set_corner_radius(content, radius);
    wm_content_set_z_index(content, wm_content_get_z_index(view) - .001);
    wm_content_set_workspace(content, view->workspace_x, view->workspace_y, view->workspace_width, view->workspace_height);
    wm_content_set_box(content, box.x, box.y, box.width, box.height);
    effect->placed = true;
}

void wm_background_effects_place(struct wm_background_effects* effects){
    if(wl_list_empty(&effects->effects)) return;
    struct wm_background_effect* effect;
    wl_list_for_each(effect, &effects->effects, link) effect->placed = false;

    struct wm_content* content;
    if(effects->capabilities) wl_list_for_each(content, &effects->wm_server->wm_contents, link){
        if(!wm_content_is_view(content) || wm_content_get_opacity(content) < .0001) continue;
        struct placement placement = { .view = wm_cast(wm_view, content) };
        if(!placement.view->mapped || placement.view->blurred) continue;
        int width, height;
        wm_view_get_size(placement.view, &width, &height);
        if(width <= 1 || height <= 1) continue;
        placement.x_scale = content->display_width / width;
        placement.y_scale = content->display_height / height;
        wm_view_for_each_surface(placement.view, place, &placement);
    }

    wl_list_for_each(effect, &effects->effects, link) if(!effect->placed){
        wm_content_set_box(&effect->composite.super, 0., 0., 0., 0.);
        pixman_region32_clear(&effect->composite.within.region);
    }
}
