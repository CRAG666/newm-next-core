#define _POSIX_C_SOURCE 200809L

#include <stdlib.h>
#include <assert.h>

#include "wm/wm_composite.h"
#include "wm/wm_server.h"
#include "wm/wm_output.h"
#include "wm/wm_renderer.h"
#include "wm/wm_layout.h"

#include "wm/wm_util.h"

struct wm_content_vtable wm_composite_vtable;

static void forget(struct wm_composite* comp){
    wm_blur_cache_destroy(&comp->cache.blur, comp->super.wm_server->wm_renderer);
    pixman_region32_clear(&comp->cache.valid);
    comp->cache.output = NULL;
}

void wm_composites_forget(struct wm_server* server, struct wm_output* output){
    struct wm_composite* comp;
    wl_list_for_each(comp, &server->wm_composites, link) if(comp->cache.output == output) forget(comp);
}

void wm_composite_init(struct wm_composite* comp, struct wm_server* server){
    wm_content_init(&comp->super, server);
    comp->super.vtable = &wm_composite_vtable;
    wl_list_init(&comp->link);
    comp->cache.output = NULL;
    comp->cache.blur = (struct wm_blur_cache){ 0 };
    pixman_region32_init(&comp->cache.valid);
    comp->within.limited = false;
    pixman_region32_init(&comp->within.region);
    wm_composite_restack(comp);
    comp->type = WM_COMPOSITE_BLUR;

    comp->params.n_params_float = 0;
    comp->params.n_params_int = 0;
    comp->params.params_float = NULL;
    comp->params.params_int = NULL;
}

static void wm_composite_destroy(struct wm_content* super){
    wm_content_base_destroy(super);
    struct wm_composite* comp = wm_cast(wm_composite, super);
    wl_list_remove(&comp->link);
    forget(comp);
    pixman_region32_fini(&comp->cache.valid);
    pixman_region32_fini(&comp->within.region);

    free(comp->params.params_float);
    free(comp->params.params_int);
}

void wm_composite_set_type(struct wm_composite* comp, const char* type, int n_params_int, int* params_int, int n_params_float, float* params_float){
    assert(!strcmp(type, "blur"));
    comp->type = WM_COMPOSITE_BLUR;
    forget(comp);

    free(comp->params.params_int);
    free(comp->params.params_float);
    comp->params.n_params_int = n_params_int;
    comp->params.params_int = params_int;
    comp->params.n_params_float = n_params_float;
    comp->params.params_float = params_float;

    wm_layout_damage_from(comp->super.wm_server->wm_layout, &comp->super, NULL);
}

static void wm_composite_render(struct wm_content* super, struct wm_output* output, pixman_region32_t* output_damage, struct timespec now){
    // Nop
}

static int blur_radius(const struct wm_composite* comp){
    return comp->params.n_params_int >= 1 ? comp->params.params_int[0] : 1;
}

static int blur_passes(const struct wm_composite* comp){
    return comp->params.n_params_int >= 2 ? comp->params.params_int[1] : 2;
}

/* Each pass looks radius pixels of its target around, on the way down and up again */
static int blur_extend(int passes, int radius){
    return 2 * radius * pow(2., passes);
}

static int wm_composite_extend(struct wm_composite* comp){
    return blur_extend(blur_passes(comp), blur_radius(comp));
}

static void wm_composite_get_effective_box(struct wm_composite* composite, struct wm_output* output, struct wlr_box* box){
    double display_x, display_y, display_w, display_h;
    wm_content_get_box(&composite->super, &display_x, &display_y, &display_w, &display_h);

    box->x = round((display_x - output->layout_x) * output->wlr_output->scale);
    box->y = round((display_y - output->layout_y) * output->wlr_output->scale);
    box->width = round(display_w * output->wlr_output->scale);
    box->height = round(display_h * output->wlr_output->scale);

    if(wm_content_has_workspace(&composite->super)){
        double ws_x, ws_y, ws_w, ws_h;
        wm_content_get_workspace(&composite->super, &ws_x, &ws_y, &ws_w, &ws_h);

        struct wlr_box workspace_box = {
            .x = round((ws_x - output->layout_x) * output->wlr_output->scale),
            .y = round((ws_y - output->layout_y) * output->wlr_output->scale),
            .width = round(ws_w * output->wlr_output->scale),
            .height = round(ws_h * output->wlr_output->scale)};
        wlr_box_intersection(box, box, &workspace_box);
    }
}

void wm_composite_set_within(struct wm_composite* comp, const pixman_region32_t* region, double x, double y, double x_scale, double y_scale){
    if(comp->within.x == x && comp->within.y == y && comp->within.x_scale == x_scale && comp->within.y_scale == y_scale &&
            pixman_region32_equal(&comp->within.region, region)) return;
    wm_layout_damage_from(comp->super.wm_server->wm_layout, &comp->super, NULL);
    pixman_region32_copy(&comp->within.region, region);
    comp->within.x = x;
    comp->within.y = y;
    comp->within.x_scale = x_scale;
    comp->within.y_scale = y_scale;
    wm_layout_damage_from(comp->super.wm_server->wm_layout, &comp->super, NULL);
}

/* Where there is something to be blurred. Rectangles next to each other stay so, whatever the scale is */
static void init_region(pixman_region32_t* region, struct wm_composite* comp, struct wm_output* output, const struct wlr_box* box){
    if(!comp->within.limited){
        pixman_region32_init_rect(region, box->x, box->y, box->width, box->height);
        return;
    }
    int n;
    const pixman_box32_t* rects = pixman_region32_rectangles(&comp->within.region, &n);
    if(!n){
        pixman_region32_init(region);
        return;
    }
    pixman_box32_t* scaled = malloc(n * sizeof(pixman_box32_t));
    if(!scaled) abort();
    double scale = output->wlr_output->scale, x_scale = comp->within.x_scale * scale, y_scale = comp->within.y_scale * scale;
    double x = (comp->super.display_x + comp->within.x - output->layout_x) * scale, y = (comp->super.display_y + comp->within.y - output->layout_y) * scale;
    for(int i=0; i<n; i++) scaled[i] = (pixman_box32_t){
        round(x + rects[i].x1 * x_scale), round(y + rects[i].y1 * y_scale), round(x + rects[i].x2 * x_scale), round(y + rects[i].y2 * y_scale)
    };
    pixman_region32_init_rects(region, scaled, n);
    pixman_region32_intersect_rect(region, region, box->x, box->y, box->width, box->height);
    free(scaled);
}

static void wm_composite_damage_output(struct wm_content* super, struct wm_output* output, struct wlr_surface* origin){
    struct wm_composite* comp = wm_cast(wm_composite, super);
    if(!comp->within.limited){
        wm_content_damage_output_base(super, output, origin);
        return;
    }
    struct wlr_box box;
    wm_composite_get_effective_box(comp, output, &box);
    if(wlr_box_empty(&box)) return;
    pixman_region32_t region;
    init_region(&region, comp, output, &box);
    if(pixman_region32_not_empty(&region)) wm_layout_damage_output(output->wm_layout, output, &region, super);
    pixman_region32_fini(&region);
}

void wm_composite_restack(struct wm_composite* comp){
    pixman_region32_clear(&comp->cache.valid);
    wl_list_remove(&comp->link);

    struct wl_list* above = &comp->super.wm_server->wm_composites;
    struct wm_composite* it;
    wl_list_for_each(it, &comp->super.wm_server->wm_composites, link){
        if(it->super.z_index <= comp->super.z_index) break;
        above = &it->link;
    }
    wl_list_insert(above, &comp->link);
}

/* All around region, but only within box */
static void add_extended(pixman_region32_t* extended_region, pixman_region32_t* region, int extend, const struct wlr_box* box){
    int nrects;
    pixman_box32_t* rects = pixman_region32_rectangles(region, &nrects);
    for(int i = 0; i < nrects; i++){
        struct wlr_box extended = {
            .x = rects[i].x1 - extend,
            .y = rects[i].y1 - extend,
            .width = rects[i].x2 - rects[i].x1 + 2*extend,
            .height = rects[i].y2 - rects[i].y1 + 2*extend
        };
        struct wlr_box inters;
        if(!wlr_box_intersection(&inters, &extended, box)) continue;
        pixman_region32_union_rect(extended_region, extended_region, inters.x, inters.y, inters.width, inters.height);
    }
}

void wm_composites_propagate_damage(struct wm_server* server, struct wm_output* output, struct wm_content* from, pixman_region32_t* damage){
    if(wl_list_empty(&server->wm_composites)) return;

    /* From bottom to top, each composite takes into account what the ones below have damaged */
    pixman_region32_t total, added;
    pixman_region32_init(&total);
    pixman_region32_init(&added);
    pixman_region32_copy(&total, damage);

    struct wm_composite* comp;
    wl_list_for_each_reverse(comp, &server->wm_composites, link){
        if(&comp->super == from || comp->super.z_index <= from->z_index) continue;
        pixman_region32_clear(&added);
        struct wlr_box box;
        wm_composite_get_effective_box(comp, output, &box);
        if(wlr_box_empty(&box)) continue;
        add_extended(&added, &total, wm_composite_extend(comp), &box);
        if(comp->within.limited){
            pixman_region32_t region;
            init_region(&region, comp, output, &box);
            pixman_region32_intersect(&added, &added, &region);
            pixman_region32_fini(&region);
        }
        if(!pixman_region32_not_empty(&added)) continue;
        if(comp->cache.output == output) pixman_region32_subtract(&comp->cache.valid, &comp->cache.valid, &added);
        wm_output_damage(output, &added);
        pixman_region32_union(&total, &total, &added);
    }

    pixman_region32_fini(&added);
    pixman_region32_fini(&total);
}

/* There is no use in keeping what is only valid for a single frame of an animation */
static bool find_cache(struct wm_composite* comp, struct wm_output* output, const struct wlr_box* box){
    struct wlr_box screen = { 0 }, visible;
    wlr_output_transformed_resolution(output->wlr_output, &screen.width, &screen.height);
    bool is_visible = wlr_box_intersection(&visible, box, &screen);
    if(comp->cache.output == output && (!is_visible || !wlr_box_equal(box, &comp->cache.box))) forget(comp);
    if(!is_visible) return false;
    if(!comp->cache.output){
        comp->cache.output = output;
        comp->cache.box = *box;
        return false;
    }
    return comp->cache.output == output && (comp->cache.blur.texture ||
            wm_blur_cache_create(&comp->cache.blur, comp->super.wm_server->wm_renderer, &visible, blur_radius(comp)));
}

void wm_compose_chain_apply(struct wm_compose_chain* chain, struct wm_output* output){
    struct wm_composite* comp = chain->composite;
    struct wlr_box box;
    wm_composite_get_effective_box(comp, output, &box);
    bool is_cached = comp->cache.output == output && comp->cache.blur.texture;
    wm_renderer_apply_blur(comp->super.wm_server->wm_renderer, &chain->composite_output, &chain->outdated, is_cached ? &comp->cache.blur : NULL,
            wm_composite_extend(comp), &box, blur_radius(comp), blur_passes(comp), output->wlr_output->scale * comp->super.corner_radius);
    if(is_cached) pixman_region32_union(&comp->cache.valid, &comp->cache.valid, &chain->outdated);
}

bool wm_compose_chain_is_outdated(const struct wm_compose_chain* chain){
    for(const struct wm_compose_chain* at=chain; at; at=at->lower) if(at->composite && pixman_region32_not_empty(&at->outdated)) return true;
    return false;
}

bool wm_content_is_composite(struct wm_content* content){
    return content->vtable == &wm_composite_vtable;
}

static void wm_composite_printf(FILE* file, struct wm_content* super){
    struct wm_composite* comp = wm_cast(wm_composite, super);
    fprintf(file, "wm_composite (%f, %f - %f, %f)\n", comp->super.display_x, comp->super.display_y, comp->super.display_width, comp->super.display_height);
}

struct wm_content_vtable wm_composite_vtable = {
    .destroy = &wm_composite_destroy,
    .render = &wm_composite_render,
    .damage_output = &wm_composite_damage_output,
    .printf = &wm_composite_printf
};


static struct wm_compose_chain* create_chain(struct wm_compose_chain* higher, struct wm_content* content){
    struct wm_compose_chain* chain = calloc(1, sizeof(struct wm_compose_chain));
    if(!chain) abort();
    chain->higher = higher;
    if(content){
        chain->composite = wm_cast(wm_composite, content);
        chain->z_index = wm_content_get_z_index(content);
    }
    pixman_region32_init(&chain->damage);
    pixman_region32_init(&chain->composite_output);
    pixman_region32_init(&chain->outdated);
    return chain;
}

/*
 * What is covered by something opaque is not blurred. It stays outdated, as windows nobody is able to see are not drawn either
 */
struct wm_compose_chain* wm_compose_chain_from_damage(struct wm_server* server, struct wm_output* output, pixman_region32_t* damage){
    struct wm_compose_chain* result = create_chain(NULL, NULL), *at = result;
    pixman_region32_copy(&result->damage, damage);
    if(wl_list_empty(&server->wm_composites)) return result;

    pixman_region32_t opaque;
    pixman_region32_init(&opaque);
    struct wm_content* content;
    wl_list_for_each(content, &server->wm_contents, link){
        if(!wm_content_is_composite(content)){
            wm_content_add_opaque(content, output, &opaque);
            continue;
        }
        struct wm_composite* comp = wm_cast(wm_composite, content);
        struct wlr_box box;
        wm_composite_get_effective_box(comp, output, &box);
        pixman_region32_t region;
        init_region(&region, comp, output, &box);
        const pixman_box32_t* extents = pixman_region32_extents(&region);
        bool is_cached = find_cache(comp, output, &(struct wlr_box){ extents->x1, extents->y1, extents->x2 - extents->x1, extents->y2 - extents->y1 });

        struct wm_compose_chain* chain = create_chain(at, content);
        pixman_region32_intersect(&chain->composite_output, &at->damage, &region);
        pixman_region32_fini(&region);
        pixman_region32_subtract(&chain->composite_output, &chain->composite_output, &opaque);
        if(!pixman_region32_not_empty(&chain->composite_output)){
            wm_compose_chain_free(chain);
            continue;
        }

        pixman_region32_copy(&chain->outdated, &chain->composite_output);
        if(is_cached) pixman_region32_subtract(&chain->outdated, &chain->outdated, &comp->cache.valid);

        int extend = wm_composite_extend(comp);
        struct wlr_box around = { box.x - extend, box.y - extend, box.width + 2*extend, box.height + 2*extend };
        /* Neither below something opaque nor below what is blurred already, apart from its corners, anything is in sight */
        pixman_region32_t hidden;
        pixman_region32_init(&hidden);
        pixman_region32_subtract(&hidden, &chain->composite_output, &chain->outdated);
        int corner = ceil(output->wlr_output->scale * wm_content_get_corner_radius(content));
        if(corner > 0) wm_subtract_corners(&hidden, &box, corner);
        pixman_region32_union(&hidden, &hidden, &opaque);
        pixman_region32_subtract(&chain->damage, &at->damage, &hidden);
        pixman_region32_fini(&hidden);
        add_extended(&chain->damage, &chain->outdated, extend, &around);
        at->lower = chain;
        at = chain;
    }
    pixman_region32_fini(&opaque);
    return result;
}

void wm_compose_chain_free(struct wm_compose_chain* chain){
    if(chain->lower) wm_compose_chain_free(chain->lower);
    pixman_region32_fini(&chain->damage);
    pixman_region32_fini(&chain->composite_output);
    pixman_region32_fini(&chain->outdated);
    free(chain);
}
