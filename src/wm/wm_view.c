#define _POSIX_C_SOURCE 200809L

#include <assert.h>
#include <stdlib.h>
#include <wayland-server.h>
#include <wlr/types/wlr_alpha_modifier_v1.h>
#include <wlr/types/wlr_xdg_shell.h>
#include <wlr/util/log.h>
#include <wlr/util/region.h>
#include <wlr/types/wlr_buffer.h>
#include <wlr/render/allocator.h>
#include <wlr/render/drm_format_set.h>
#include <wlr/render/pass.h>
#include <wlr/util/transform.h>
#include <drm_fourcc.h>

#include <wlr/types/wlr_presentation_time.h>
#include "wm/wm_view.h"
#include "wm/wm_seat.h"
#include "wm/wm_output.h"
#include "wm/wm_renderer.h"
#include "wm/wm_server.h"
#include "wm/wm_session_lock.h"
#include "wm/wm_layout.h"
#include "wm/wm_config.h"
#include "wm/wm.h"

#include "wm/wm_util.h"

struct wm_content_vtable wm_view_vtable;

static void clear_snapshot(struct wm_view* view){
    wlr_texture_destroy(view->snapshot.texture);
    view->snapshot.texture = NULL;
}

/* 1 just after the client resized the view, 0 if there is nothing (left) to be blended */
static double get_snapshot_opacity(struct wm_view* view){
    if(!view->snapshot.texture) return 0.;

    double duration = view->super.wm_server->wm_config->resize_blend_time * 1000.;
    double at = duration > 0. ? (wm_now_msec() - view->snapshot.started_msec) / duration : 1.;
    if(at >= 1.) return 0.;
    return 1. - at * at * (3. - 2. * at);
}

struct snapshot_data {
    struct wm_renderer* renderer;
    struct wlr_render_pass* pass;
    int offset_x, offset_y;
    double scale;
};

static void add_to_snapshot(struct wlr_surface* surface, int sx, int sy, bool constrained, void* data){
    struct snapshot_data* sdata = data;

    /* Popups are not scaled with their contents */
    struct wlr_texture* texture = wlr_surface_get_texture(surface);
    if(!constrained || !texture) return;

    struct wlr_render_texture_options options = {
        .texture = texture,
        .dst_box = {
            .x = round((sx - sdata->offset_x) * sdata->scale),
            .y = round((sy - sdata->offset_y) * sdata->scale),
            .width = round(surface->current.width * sdata->scale),
            .height = round(surface->current.height * sdata->scale)
        },
        .transform = wlr_output_transform_invert(surface->current.transform),
        .filter_mode = WLR_SCALE_FILTER_BILINEAR
    };
    wlr_surface_get_buffer_source_box(surface, &options.src_box);
    wm_renderer_sync_surface(sdata->renderer, surface, &options);
    wlr_render_pass_add_texture(sdata->pass, &options);
}

/*
 * Has to be a copy: clients wait for their buffers to be released, some do not draw anything new before
 */
static struct wlr_texture* take_snapshot(struct wm_view* view, struct wlr_surface* surface, int offset_x, int offset_y, int width, int height){
    struct wm_server* server = view->super.wm_server;
    struct wlr_renderer* renderer = server->wm_renderer->wlr_renderer;

    const struct wlr_drm_format_set* formats = wlr_renderer_get_texture_formats(renderer, WLR_BUFFER_CAP_DMABUF);
    const struct wlr_drm_format* format = formats ? wlr_drm_format_set_get(formats, DRM_FORMAT_ARGB8888) : NULL;
    if(!format) return NULL;

    struct snapshot_data data = {
        .renderer = server->wm_renderer,
        .offset_x = offset_x, .offset_y = offset_y,
        .scale = surface->current.scale
    };
    width = round(width * data.scale);
    height = round(height * data.scale);

    struct wlr_buffer* buffer = wlr_allocator_create_buffer(server->wlr_allocator, width, height, format);
    if(!buffer) return NULL;

    struct wlr_texture* result = NULL;
    data.pass = wm_renderer_begin_pass(server->wm_renderer, buffer);
    if(data.pass){
        wlr_render_pass_add_rect(data.pass, &(struct wlr_render_rect_options){
            .box = { .width = width, .height = height },
            .blend_mode = WLR_RENDER_BLEND_MODE_NONE
        });
        wm_view_for_each_surface(view, add_to_snapshot, &data);
        if(wm_renderer_submit_pass(server->wm_renderer, data.pass)){
            result = wlr_texture_from_buffer(renderer, buffer);
        }
    }
    /* Lives as long as the texture */
    wlr_buffer_drop(buffer);
    return result;
}

void wm_view_before_commit(struct wm_view* view, struct wlr_surface* surface, int offset_x, int offset_y, int width, int height){
    if(get_snapshot_opacity(view) <= 0.) clear_snapshot(view);

    if(!view->mapped || width < 2 || height < 2 || view->super.wm_server->wm_config->resize_blend_time <= 0.) return;
    if(surface->pending.width == surface->current.width && surface->pending.height == surface->current.height) return;
    if(surface->pending.width < 2 || surface->pending.height < 2) return;

    /* No blending needed if it is not displayed scaled, e.g. during an interactive resize */
    double x, y, w, h;
    wm_content_get_box(&view->super, &x, &y, &w, &h);
    if(fabs(w / width - 1.) < 0.02 && fabs(h / height - 1.) < 0.02) return;

    clear_snapshot(view);
    view->snapshot.texture = take_snapshot(view, surface, offset_x, offset_y, width, height);
    view->snapshot.started_msec = wm_now_msec();
}

void wm_view_base_init(struct wm_view* view, struct wm_server* server){
    wm_content_init(&view->super, server);

    view->super.vtable = &wm_view_vtable;

    static uint64_t last_id = 0;
    view->id = ++last_id;

    /* Abstract class */
    view->vtable = NULL;

    view->floating = false;
    view->mapped = false;
    view->inhibiting_idle = false;
    view->accepts_input = true;

    view->shows_csd = false;

    wl_array_init(&view->surfaces);
    wl_array_init(&view->surfaces_changed);
    wl_array_init(&view->surfaces_next);
    view->foreign_toplevel = NULL;
    view->snapshot.texture = NULL;
    view->suspended = false;
    view->awake_until_msec = 0.;
}

static void wm_view_base_destroy(struct wm_content* super){
    struct wm_view* view = wm_cast(wm_view, super);
    struct wm_seat* seat = super->wm_server->wm_seat;
    if(seat->focused_view == view) seat->focused_view = NULL;

    clear_snapshot(view);
    wm_foreign_toplevel_destroy(view);

    (view->vtable->destroy)(view);
    wl_array_release(&view->surfaces);
    wl_array_release(&view->surfaces_changed);
    wl_array_release(&view->surfaces_next);
    wm_content_base_destroy(super);
}

bool wm_content_is_view(struct wm_content* content){
    return content->vtable == &wm_view_vtable;
}

bool wm_view_is_focused(const struct wm_view* view){
    return view->super.wm_server->wm_seat->focused_view == view;
}

bool wm_view_shows_csd(struct wm_view* view){
    return view->shows_csd;
}

void wm_view_mapping_changed(struct wm_view* view){
    wm_layout_damage_whole(view->super.wm_server->wm_layout);
    wm_server_set_constant_damage_mode(view->super.wm_server, 2);
}

void wm_view_set_inhibiting_idle(struct wm_view* view, bool inhibiting_idle){
    if(view->inhibiting_idle == inhibiting_idle) return;
    view->inhibiting_idle = inhibiting_idle;
    wm_callback_view_event(view, "inhibit_idle");
}
bool wm_view_is_inhibiting_idle(struct wm_view* view){
    return view->inhibiting_idle;
}

struct render_data {
    struct wm_output *output;
    pixman_region32_t* damage;
    struct timespec when;
    double x;
    double y;
    double x_scale;
    double y_scale;
    double opacity;
    double corner_radius;
    double lock_perc;
    double mask_x;
    double mask_y;
    double mask_w;
    double mask_h;
};


/* Where it is in pixels of the output, false if this is somewhere else */
static bool place_surface(const struct render_data* rdata, const struct wlr_surface* surface, int sx, int sy, bool constrained, struct wlr_box* box, struct wlr_box* mask){
    const struct wm_output* output = rdata->output;
    double scale = output->wlr_output->scale;
    *box = (struct wlr_box){
        .x = round((rdata->x + sx * rdata->x_scale) * scale),
        .y = round((rdata->y + sy * rdata->y_scale) * scale),
        .width = round(surface->current.width * rdata->x_scale * scale),
        .height = round(surface->current.height * rdata->y_scale * scale)
    };
    *mask = *box;
    if(constrained) *mask = (struct wlr_box){
        .x = round(rdata->mask_x * scale),
        .y = round(rdata->mask_y * scale),
        .width = round(rdata->mask_w * scale),
        .height = round(rdata->mask_h * scale)
    };

    struct wlr_box screen = { 0 }, visible;
    wlr_output_transformed_resolution(output->wlr_output, &screen.width, &screen.height);
    return wlr_box_intersection(&visible, box, &screen) && wlr_box_intersection(&visible, &visible, mask);
}

static void render_surface(struct wlr_surface *surface, int sx, int sy,
        bool constrained, void *data) {
    struct render_data *rdata = data;
    struct wm_output *output = rdata->output;

    struct wlr_texture *texture = wlr_surface_get_texture(surface);
    struct wlr_box box, mask;
    if(!texture || !place_surface(rdata, surface, sx, sy, constrained, &box, &mask)) return;

    const struct wlr_alpha_modifier_surface_v1_state* alpha = wlr_alpha_modifier_v1_get_surface_state(surface);
    wm_renderer_render_texture_at(output->wm_server->wm_renderer, rdata->damage, surface, texture, &box,
                                  rdata->opacity * (alpha ? alpha->multiplier : 1.),
                                  &mask,
                                  constrained ? rdata->corner_radius * output->wlr_output->scale : 0., rdata->lock_perc);

    /* Notify client */
    wlr_presentation_surface_textured_on_output(surface, output->wlr_output);
    wlr_surface_send_frame_done(surface, &rdata->when);
}

/* A pixel of the client is a pixel of the output */
static bool is_exact(struct wlr_surface* surface, const struct wlr_box* box){
    struct wlr_fbox source;
    wlr_surface_get_buffer_source_box(surface, &source);
    bool rotated = surface->current.transform & WL_OUTPUT_TRANSFORM_90;
    return (rotated ? source.height : source.width) == box->width && (rotated ? source.width : source.height) == box->height;
}

/* Everything it covers completely, damage is the region to add it to */
static void add_opaque(struct wlr_surface* surface, int sx, int sy, bool constrained, void* data){
    const struct render_data* rdata = data;
    const struct wlr_alpha_modifier_surface_v1_state* alpha = wlr_alpha_modifier_v1_get_surface_state(surface);
    struct wlr_box box, mask;
    if(!wlr_surface_get_texture(surface) || (alpha && alpha->multiplier < 1.) || pixman_region32_empty(&surface->opaque_region) ||
            !place_surface(rdata, surface, sx, sy, constrained, &box, &mask)) return;

    /* Scaled, the filter mixes in what is next to it */
    double x_scale = box.width / (double)surface->current.width, y_scale = box.height / (double)surface->current.height;
    bool exact = is_exact(surface, &box);
    int soft_x = exact ? 0 : ceil(fmax(1., x_scale)), soft_y = exact ? 0 : ceil(fmax(1., y_scale));

    pixman_region32_t region;
    pixman_region32_init(&region);
    int n;
    const pixman_box32_t* rects = pixman_region32_rectangles(&surface->opaque_region, &n);
    for(int i=0; i<n; i++){
        int x0 = ceil(rects[i].x1 * x_scale) + soft_x, y0 = ceil(rects[i].y1 * y_scale) + soft_y;
        int x1 = floor(rects[i].x2 * x_scale) - soft_x, y1 = floor(rects[i].y2 * y_scale) - soft_y;
        if(x0 < x1 && y0 < y1) pixman_region32_union_rect(&region, &region, box.x + x0, box.y + y0, x1 - x0, y1 - y0);
    }
    pixman_region32_intersect_rect(&region, &region, mask.x, mask.y, mask.width, mask.height);

    int radius = constrained ? ceil(rdata->corner_radius * rdata->output->wlr_output->scale) : 0;
    if(radius > 0){
        wm_subtract_corners(&region, &mask, radius);
    }
    pixman_region32_union(rdata->damage, rdata->damage, &region);
    pixman_region32_fini(&region);
}

struct covering {
    const struct render_data* rdata;
    bool visible;
    struct wlr_surface* surface; // The topmost one which is visible, if it covers the output
};

static void find_covering(struct wlr_surface* surface, int sx, int sy, bool constrained, void* data){
    struct covering* covering = data;
    struct wlr_box box, mask, screen = { 0 };
    if(!wlr_surface_get_texture(surface) || !place_surface(covering->rdata, surface, sx, sy, constrained, &box, &mask)) return;
    wlr_output_transformed_resolution(covering->rdata->output->wlr_output, &screen.width, &screen.height);
    const struct wlr_alpha_modifier_surface_v1_state* alpha = wlr_alpha_modifier_v1_get_surface_state(surface);
    pixman_box32_t whole = { 0, 0, surface->current.width, surface->current.height };
    bool covers = wlr_box_equal(&box, &screen) && is_exact(surface, &box) && wlr_box_contains_box(&mask, &screen) && (!alpha || alpha->multiplier >= 1.) &&
        pixman_region32_contains_rectangle(&surface->opaque_region, &whole) == PIXMAN_REGION_IN;
    covering->surface = covers ? surface : NULL;
    covering->visible = true;
}

static void render_snapshot(struct wm_view* view, struct render_data* rdata, double display_width, double display_height, double opacity){
    double scale = rdata->output->wlr_output->scale;

    /* Same place as what is actually the window now */
    int offset_x, offset_y;
    wm_view_get_offset(view, &offset_x, &offset_y);
    struct wlr_box box = {
        .x = round((rdata->x + offset_x * rdata->x_scale) * scale),
        .y = round((rdata->y + offset_y * rdata->y_scale) * scale),
        .width = round(display_width * scale),
        .height = round(display_height * scale)};
    struct wlr_box mask = {
        .x = round(rdata->mask_x * scale),
        .y = round(rdata->mask_y * scale),
        .width = round(rdata->mask_w * scale),
        .height = round(rdata->mask_h * scale)};
    if(box.width < 1 || box.height < 1) return;

    wm_renderer_render_texture_at(rdata->output->wm_server->wm_renderer, rdata->damage, NULL, view->snapshot.texture, &box,
                                  rdata->opacity * opacity, &mask, rdata->corner_radius * scale, rdata->lock_perc);
}

static struct render_data init_render_data(struct wm_view* view, struct wm_output* output, pixman_region32_t* region){
    int width, height;
    wm_view_get_size(view, &width, &height);

    double display_x, display_y, display_width, display_height;
    wm_content_get_box(&view->super, &display_x, &display_y, &display_width,
            &display_height);
    double mask_x, mask_y, mask_w, mask_h;
    wm_content_get_mask(&view->super, &mask_x, &mask_y, &mask_w, &mask_h);

    // Firefox starts off as a 1x1 view which causes subsurfaces to be scaled up,
    // that's why we require at least size 2x2 for the root surface
    bool scaled_up = width <= 1 && (width < 1 || display_width > width);
    return (struct render_data){
        .output = output,
        .damage = region,
        .x = display_x - output->layout_x,
        .y = display_y - output->layout_y,
        .opacity = wm_content_get_opacity(&view->super),
        .x_scale = scaled_up ? 0 : display_width / width,
        .y_scale = scaled_up ? 0 : display_height / height,
        .corner_radius = wm_content_get_corner_radius(&view->super),
        .lock_perc = view->super.lock_enabled ? 0.0 : view->super.wm_server->lock_perc,
        .mask_x = display_x - output->layout_x + mask_x,
        .mask_y = display_y - output->layout_y + mask_y,
        .mask_w = mask_w,
        .mask_h = mask_h
    };
}

/*
 * Clients which are out of sight stop to draw, and to use the battery
 */
#define AWAKE_MSEC 10000.

static void set_suspended(struct wm_view* view, bool suspended){
    if(view->suspended == suspended || !view->vtable->set_suspended) return;
    view->suspended = suspended;
    (*view->vtable->set_suspended)(view, suspended);
}

void wm_view_wake(struct wm_view* view){
    view->awake_until_msec = wm_now_msec() + AWAKE_MSEC;
    set_suspended(view, false);
    wm_server_note_drawn(view->super.wm_server);
}

static void find_in_sight(struct wm_server* server){
    struct wm_content* content;
    wl_list_for_each(content, &server->wm_contents, link) if(wm_content_is_view(content)) wm_cast(wm_view, content)->in_sight = false;
    struct wm_output* output;
    wl_list_for_each(output, &server->wm_layout->wm_outputs, link) wm_output_find_in_sight(output);
}

bool wm_view_is_in_sight(struct wm_view* view){
    find_in_sight(view->super.wm_server);
    return view->in_sight;
}

bool wm_view_suspend_hidden(struct wm_server* server){
    find_in_sight(server);
    bool pending = false;
    struct wm_content* content;
    wl_list_for_each(content, &server->wm_contents, link){
        if(!wm_content_is_view(content)) continue;
        struct wm_view* view = wm_cast(wm_view, content);
        if(!view->mapped || view->suspended || wm_foreign_toplevel_is_captured(view) || view->in_sight) continue;
        if(wm_now_msec() < view->awake_until_msec) pending = true;
        else set_suspended(view, true);
    }
    return pending;
}

static void wm_view_render(struct wm_content* super, struct wm_output* output, pixman_region32_t* output_damage, struct timespec now){
    struct wm_view* view = wm_cast(wm_view, super);

    if (!view->mapped) {
        return;
    }

    if(view->suspended) set_suspended(view, false);

    struct render_data rdata = init_render_data(view, output, output_damage);
    rdata.when = now;
    wm_view_for_each_surface(view, render_surface, &rdata);

    double snapshot_opacity = get_snapshot_opacity(view);
    if(snapshot_opacity > 0.){
        double x, y, width, height;
        wm_content_get_box(super, &x, &y, &width, &height);
        render_snapshot(view, &rdata, width, height, snapshot_opacity);
        wm_layout_damage_from(view->super.wm_server->wm_layout, &view->super, NULL);
    }else{
        clear_snapshot(view);
    }
}

static void wm_view_add_opaque(struct wm_content* super, struct wm_output* output, pixman_region32_t* region){
    struct wm_view* view = wm_cast(wm_view, super);
    struct render_data rdata = init_render_data(view, output, region);
    if(view->mapped && rdata.opacity >= 1. && rdata.lock_perc <= 0.) wm_view_for_each_surface(view, add_opaque, &rdata);
}

bool wm_view_is_visible(struct wm_view* view, struct wm_output* output, struct wlr_surface** covering){
    struct render_data rdata = init_render_data(view, output, NULL);
    struct covering found = { .rdata = &rdata };
    if(view->mapped) wm_view_for_each_surface(view, find_covering, &found);
    bool plain = rdata.opacity >= 1. && rdata.lock_perc <= 0. && rdata.corner_radius <= 0. && get_snapshot_opacity(view) <= 0.;
    *covering = plain ? found.surface : NULL;
    return found.visible;
}

struct cover_data {
    const struct render_data* rdata;
    pixman_region32_t* seen;
    bool visible;
};

static void find_uncovered(struct wlr_surface* surface, int sx, int sy, bool constrained, void* data){
    struct cover_data* cover = data;
    struct wlr_box box, mask;
    if(cover->visible || !wlr_surface_get_texture(surface) || !place_surface(cover->rdata, surface, sx, sy, constrained, &box, &mask)) return;
    wlr_box_intersection(&box, &box, &mask);
    pixman_box32_t extents = { box.x, box.y, box.x + box.width, box.y + box.height };
    cover->visible = pixman_region32_contains_rectangle(cover->seen, &extents) != PIXMAN_REGION_OUT;
}

bool wm_view_is_uncovered(struct wm_view* view, struct wm_output* output, pixman_region32_t* seen){
    struct render_data rdata = init_render_data(view, output, NULL);
    struct cover_data cover = { .rdata = &rdata, .seen = seen };
    if(view->mapped) wm_view_for_each_surface(view, find_uncovered, &cover);
    return cover.visible;
}

struct damage_data {
    struct wm_content *owner;
    struct wm_output *output;
    double x;
    double y;
    double x_scale;
    double y_scale;
    double ws_x;
    double ws_y;
    double ws_w;
    double ws_h;
    struct wlr_surface* origin;
};

struct wm_view_surface {
    struct wlr_surface* surface; // Only for comparison, might not exist anymore
    int sx, sy;
    int width, height;
};

static void track_surface(struct wlr_surface* surface, int sx, int sy, bool constrained, void* data){
    struct wl_array* surfaces = data;
    struct wm_view_surface* s = wl_array_add(surfaces, sizeof(struct wm_view_surface));
    if(!s) return;

    *s = (struct wm_view_surface){
        .surface = surface, .sx = sx, .sy = sy,
        .width = surface->current.width, .height = surface->current.height
    };
}

static bool same_surface(struct wm_view_surface* a, struct wm_view_surface* b){
    return a->surface == b->surface && a->sx == b->sx && a->sy == b->sy && a->width == b->width && a->height == b->height;
}

static void add_surfaces(struct wl_array* dest, struct wm_view_surface* surfaces, size_t n){
    if(n == 0) return;
    void* p = wl_array_add(dest, n * sizeof(struct wm_view_surface));
    if(p) memcpy(p, surfaces, n * sizeof(struct wm_view_surface));
}

void wm_view_track_surfaces(struct wm_view* view){
    struct wl_array current = view->surfaces_next;
    current.size = 0;
    wm_view_for_each_surface(view, track_surface, &current);

    struct wm_view_surface* a = view->surfaces.data;
    struct wm_view_surface* b = current.data;
    size_t n_a = view->surfaces.size / sizeof(struct wm_view_surface);
    size_t n_b = current.size / sizeof(struct wm_view_surface);

    /* Skip what is the same at the beginning and at the end */
    while(n_a > 0 && n_b > 0 && same_surface(a, b)){
        a++; n_a--;
        b++; n_b--;
    }
    while(n_a > 0 && n_b > 0 && same_surface(a + n_a - 1, b + n_b - 1)){
        n_a--;
        n_b--;
    }

    view->surfaces_changed.size = 0;
    add_surfaces(&view->surfaces_changed, a, n_a);
    add_surfaces(&view->surfaces_changed, b, n_b);

    view->surfaces_next = view->surfaces;
    view->surfaces = current;
}

static void damage_box(struct damage_data* ddata, struct wm_view_surface* surface){
    double scale = ddata->output->wlr_output->scale;
    double x = (ddata->x + surface->sx * ddata->x_scale) * scale;
    double y = (ddata->y + surface->sy * ddata->y_scale) * scale;
    double width = surface->width * ddata->x_scale * scale;
    double height = surface->height * ddata->y_scale * scale;

    pixman_region32_t region;
    pixman_region32_init_rect(&region, floor(x), floor(y), ceil(x + width) - floor(x), ceil(y + height) - floor(y));
    if(ddata->ws_w > 0.){
        double ws_x = ddata->ws_x * scale, ws_y = ddata->ws_y * scale;
        pixman_region32_intersect_rect(&region, &region, floor(ws_x), floor(ws_y),
                                       ceil(ws_x + ddata->ws_w * scale) - floor(ws_x),
                                       ceil(ws_y + ddata->ws_h * scale) - floor(ws_y));
    }

    wm_layout_damage_output(ddata->output->wm_layout, ddata->output, &region, ddata->owner);
    pixman_region32_fini(&region);
}

#define CHANGES_CONTENTS (WLR_SURFACE_STATE_BUFFER | WLR_SURFACE_STATE_SURFACE_DAMAGE | WLR_SURFACE_STATE_BUFFER_DAMAGE | WLR_SURFACE_STATE_OPAQUE_REGION | \
        WLR_SURFACE_STATE_TRANSFORM | WLR_SURFACE_STATE_SCALE | WLR_SURFACE_STATE_VIEWPORT | WLR_SURFACE_STATE_OFFSET)

static void damage_surface(struct wlr_surface *surface, int sx, int sy,
        bool constrained, void *data) {
    struct damage_data *ddata = data;
    struct wm_output *output = ddata->output;

    if(ddata->origin && ddata->origin != surface) return;

    /* Nothing new, it only wants to know when to draw the next one */
    if(ddata->origin && !(surface->current.committed & CHANGES_CONTENTS)){
        struct wlr_surface* covering;
        if(!wl_list_empty(&surface->current.frame_callback_list) && wm_view_is_visible(wm_cast(wm_view, ddata->owner), output, &covering)) wlr_output_schedule_frame(output->wlr_output);
        return;
    }

    double x = (ddata->x + sx * ddata->x_scale) * output->wlr_output->scale;
    double y = (ddata->y + sy * ddata->y_scale) * output->wlr_output->scale;
    double width = surface->current.width * ddata->x_scale * output->wlr_output->scale;
    double height = surface->current.height * ddata->y_scale * output->wlr_output->scale;

    double ws_x = ddata->ws_x * output->wlr_output->scale;
    double ws_y = ddata->ws_y * output->wlr_output->scale;
    double ws_w = ddata->ws_w * output->wlr_output->scale;
    double ws_h = ddata->ws_h * output->wlr_output->scale;

    struct wlr_box box = {
        .x = floor(x),
        .y = floor(y),
        .width = ceil(x + width) - floor(x),
        .height = ceil(y + height) - floor(y)};

    pixman_region32_t region;
    pixman_region32_init(&region);

    wlr_surface_get_effective_damage(surface, &region);

    /* origin == NULL means damage everything
     * Also clients occasionally send empty damages (Firefox, Kitty e.g.) - take this to mean damage everything */
    if(!ddata->origin || !pixman_region32_not_empty(&region)){
        pixman_region32_t region;
        pixman_region32_init(&region);

        pixman_region32_union_rect(&region, &region,
                box.x, box.y, box.width, box.height);

        if(ws_w > 0.){
            pixman_region32_intersect_rect(&region, &region,
                                           floor(ws_x),
                                           floor(ws_y),
                                           ceil(ws_x + ws_w) - floor(ws_x),
                                           ceil(ws_y + ws_h) - floor(ws_y));
        }

        wm_layout_damage_output(output->wm_layout, output, &region, ddata->owner);
        pixman_region32_fini(&region);
    }


    /* effective damage might go beyond box, so do this even if origin == NULL */
    if(pixman_region32_not_empty(&region)){
        wlr_region_scale_xy(&region, &region,
                            ddata->x_scale * output->wlr_output->scale,
                            ddata->y_scale * output->wlr_output->scale);

        pixman_region32_translate(&region, box.x, box.y);
        /* It is drawn at round(x), and filters mix in what is next to it */
        if(x != box.x || y != box.y || width != box.width || height != box.height ||
                ddata->x_scale != 1. || ddata->y_scale != 1.) wlr_region_expand(&region, &region, 1);

        if(ws_w > 0.){
            pixman_region32_intersect_rect(&region, &region,
                                           floor(ws_x),
                                           floor(ws_y),
                                           ceil(ws_x + ws_w) - floor(ws_x),
                                           ceil(ws_y + ws_h) - floor(ws_y));
        }
        wm_layout_damage_output(output->wm_layout, output, &region, ddata->owner);
        pixman_region32_fini(&region);
    }
}

static void wm_view_damage_output(struct wm_content* super, struct wm_output* output, struct wlr_surface* origin){
    struct wm_view* view = wm_cast(wm_view, super);

    int width, height;
    wm_view_get_size(view, &width, &height);

    if (width <= 0 || height <= 0) {
        return;
    }

    double display_x, display_y, display_width, display_height;
    wm_content_get_box(&view->super, &display_x, &display_y, &display_width,
            &display_height);

    double workspace_x = 0., workspace_y = 0., workspace_w = -1., workspace_h = -1.;
    if(wm_content_has_workspace(&view->super)){
        wm_content_get_workspace(&view->super, &workspace_x, &workspace_y, &workspace_w, &workspace_h);
    }

    struct damage_data ddata = {
        .owner = super,
        .output = output,
        .x = display_x - output->layout_x,
        .y = display_y - output->layout_y,
        .x_scale = display_width / width,
        .y_scale = display_height / height,
        .origin = origin,
        .ws_x = workspace_x - output->layout_x,
        .ws_y = workspace_y - output->layout_y,
        .ws_w = workspace_w,
        .ws_h = workspace_h
    };

    wm_view_for_each_surface(view, damage_surface, &ddata);

    struct wm_view_surface* changed;
    wl_array_for_each(changed, &view->surfaces_changed){
        damage_box(&ddata, changed);
    }
}

static void print_surface(struct wlr_surface *surface, int sx, int sy, bool constrained,
        void *data) {
    FILE* file = data;
    fprintf(file, "  surface (%d, %d%s) of size %d, %d: %p\n", sx, sy, constrained ? " constrained" : "", surface->current.width, surface->current.height, surface);
}

static void wm_view_printf(FILE* file, struct wm_content* super){
    struct wm_view* view = wm_cast(wm_view, super);
    const char* title;
    const char* app_id;
    const char* role;
    pid_t pid;
    uid_t uid;
    gid_t gid;
    int width;
    int height;
    wm_view_get_info(view, &title, &app_id, &role);
    wm_view_get_credentials(view, &pid, &uid, &gid);
    wm_view_get_size(view, &width, &height);

    int ox, oy;
    wm_view_get_offset(view, &ox, &oy);

    fprintf(file, "wm_view: %s, %s, %s, %d (%f, %f - %f, %f) of size %d, %d (offset = %d, %d)\n",
            title, app_id, role, pid, view->super.display_x, view->super.display_y, view->super.display_width, view->super.display_height,
            width, height, ox, oy);

    wm_view_for_each_surface(view, print_surface, file);

    wm_view_structure_printf(file, view);
}


struct wm_content_vtable wm_view_vtable = {
    .destroy = &wm_view_base_destroy,
    .render = &wm_view_render,
    .add_opaque = &wm_view_add_opaque,
    .damage_output = &wm_view_damage_output,
    .printf = &wm_view_printf
};
