#define _POSIX_C_SOURCE 200809L

#include <math.h>
#include <stdlib.h>
#include <string.h>

#include "wm/wm_widget.h"
#include "wm/wm_server.h"
#include "wm/wm_output.h"
#include "wm/wm_renderer.h"
#include "wm/wm_layout.h"

#include "wm/wm_util.h"

/* Private to wlroots */
#include <render/pixel_format.h>

struct wm_content_vtable wm_widget_vtable;

struct wm_image* wm_image_create(struct wm_server* server, uint32_t format, uint32_t stride, uint32_t width, uint32_t height, const void* data){
    struct wlr_texture* texture = wlr_texture_from_pixels(server->wm_renderer->wlr_renderer, format, stride, width, height, data);
    if(!texture) return NULL;
    struct wm_image* image = malloc(sizeof(struct wm_image));
    if(!image) abort();
    *image = (struct wm_image){ .wlr_texture = texture, .opaque = !pixel_format_has_alpha(format), .n_users = 1 };
    return image;
}

void wm_image_release(struct wm_image* image){
    if(!image || --image->n_users) return;
    wlr_texture_destroy(image->wlr_texture);
    free(image);
}

void wm_widget_init(struct wm_widget* widget, struct wm_server* server){
    wm_content_init(&widget->super, server);
    widget->super.vtable = &wm_widget_vtable;

    widget->image = NULL;

    widget->primitive.name = NULL;
    widget->primitive.params_int = NULL;
    widget->primitive.params_float = NULL;
    widget->angle_at_rest = NAN;
}

static void wm_widget_destroy(struct wm_content* super){
    struct wm_widget* widget = wm_cast(wm_widget, super);
    wm_image_release(widget->image);

    free(widget->primitive.name);
    free(widget->primitive.params_int);
    free(widget->primitive.params_float);

    wm_content_base_destroy(super);
}

void wm_widget_set_pixels(struct wm_widget* widget, uint32_t format, uint32_t stride, uint32_t width, uint32_t height, const void* data){
    struct wm_image* image = wm_image_create(widget->super.wm_server, format, stride, width, height, data);
    wm_widget_set_image(widget, image);
    wm_image_release(image);
}

void wm_widget_set_image(struct wm_widget* widget, struct wm_image* image){
    if(image) image->n_users++;
    wm_image_release(widget->image);
    widget->image = image;
    wm_widget_set_primitive(widget, NULL, 0, NULL, 0, NULL);

    wm_layout_damage_from(widget->super.wm_server->wm_layout, &widget->super, NULL);
}

/*
 * rounded_corners_border: two colors (4 each), angle, radius, width
 * reactive_border: the same, space around it, and where it is lit
 *
 * If only colors and light change, nothing within has to be repainted
 */
#define BORDER_N_PARAMS 11
#define BORDER_ANGLE 8
#define BORDER_RADIUS 9
#define BORDER_WIDTH 10
#define REACTIVE_BORDER_N_PARAMS 16
#define REACTIVE_BORDER_MARGIN 11

static bool is_recolored_border(struct wm_widget* widget, const char* name, int n_params_float, const float* params_float){
    if(!name || !widget->primitive.name || strcmp(name, widget->primitive.name) || n_params_float != widget->primitive.n_params_float) return false;

    bool reactive = !strcmp(name, "reactive_border") && n_params_float == REACTIVE_BORDER_N_PARAMS;
    if(!reactive && (strcmp(name, "rounded_corners_border") || n_params_float != BORDER_N_PARAMS)) return false;

    const float* old = widget->primitive.params_float;
    return params_float[BORDER_RADIUS] == old[BORDER_RADIUS] && params_float[BORDER_WIDTH] == old[BORDER_WIDTH] &&
        (!reactive || params_float[REACTIVE_BORDER_MARGIN] == old[REACTIVE_BORDER_MARGIN]);
}

static bool is_border(const struct wm_widget* widget){
    return widget->primitive.name && ((!strcmp(widget->primitive.name, "rounded_corners_border") && widget->primitive.n_params_float == BORDER_N_PARAMS) ||
        (!strcmp(widget->primitive.name, "reactive_border") && widget->primitive.n_params_float == REACTIVE_BORDER_N_PARAMS));
}

/* Nothing is drawn within, box is in pixels of the output */
static void subtract_inside(const struct wm_widget* widget, const struct wlr_box* box, pixman_region32_t* region){
    float margin = widget->primitive.n_params_float == REACTIVE_BORDER_N_PARAMS ? widget->primitive.params_float[REACTIVE_BORDER_MARGIN] : 0.;
    int width = ceil(margin + widget->primitive.params_float[BORDER_WIDTH]) + 2;
    int radius = ceil(margin + widget->primitive.params_float[BORDER_RADIUS]) + 2;
    if(radius < width) radius = width;
    if(box->width <= 2*radius || box->height <= 2*radius) return;

    pixman_region32_t inner;
    pixman_region32_init(&inner);
    pixman_region32_union_rect(&inner, &inner, box->x + radius, box->y + width, box->width - 2*radius, box->height - 2*width);
    pixman_region32_union_rect(&inner, &inner, box->x + width, box->y + radius, box->width - 2*width, box->height - 2*radius);
    pixman_region32_subtract(region, region, &inner);
    pixman_region32_fini(&inner);
}

static void damage_border(struct wm_widget* widget){
    struct wm_content* content = &widget->super;
    struct wm_layout* layout = content->wm_server->wm_layout;

    struct wm_output* output;
    wl_list_for_each(output, &layout->wm_outputs, link){
        if(!wm_content_is_on_output(content, output)) continue;

        double scale = output->wlr_output->scale;
        double x, y, w, h;
        wm_content_get_box(content, &x, &y, &w, &h);
        int x0 = floor((x - output->layout_x) * scale), y0 = floor((y - output->layout_y) * scale);
        int x1 = ceil((x - output->layout_x + w) * scale), y1 = ceil((y - output->layout_y + h) * scale);

        struct wlr_box box = { x0, y0, x1 > x0 ? x1 - x0 : 0, y1 > y0 ? y1 - y0 : 0 };
        pixman_region32_t region;
        pixman_region32_init_rect(&region, box.x, box.y, box.width, box.height);
        subtract_inside(widget, &box, &region);
        if(wm_content_has_workspace(content)){
            wm_content_get_workspace(content, &x, &y, &w, &h);
            x0 = floor((x - output->layout_x) * scale);
            y0 = floor((y - output->layout_y) * scale);
            pixman_region32_intersect_rect(&region, &region, x0, y0,
                    ceil((x - output->layout_x + w) * scale) - x0, ceil((y - output->layout_y + h) * scale) - y0);
        }
        wm_layout_damage_output(layout, output, &region, content);
        pixman_region32_fini(&region);
    }
}

void wm_widget_set_primitive(struct wm_widget* widget, char* name, int n_params_int, int* params_int, int n_params_float, float* params_float){
    bool recolored = is_recolored_border(widget, name, n_params_float, params_float);

    if(widget->primitive.name) free(widget->primitive.name);
    if(widget->primitive.params_int) free(widget->primitive.params_int);
    if(widget->primitive.params_float) free(widget->primitive.params_float);

    widget->primitive.name = NULL;
    widget->primitive.params_int = NULL;
    widget->primitive.params_float = NULL;

    widget->primitive.name = name;
    widget->primitive.params_int = params_int;
    widget->primitive.params_float = params_float;

    widget->primitive.n_params_int = n_params_int;
    widget->primitive.n_params_float = n_params_float;

    if(name){
        wm_image_release(widget->image);
        widget->image = NULL;
    }

    if(recolored){
        damage_border(widget);
    }else{
        wm_layout_damage_from(widget->super.wm_server->wm_layout, &widget->super, NULL);
    }
}


/* In pixels of the output */
static struct wlr_box find_box(struct wm_widget* widget, const struct wm_output* output){
    double x, y, w, h, scale = output->wlr_output->scale;
    wm_content_get_box(&widget->super, &x, &y, &w, &h);
    return (struct wlr_box){
        .x = round((x - output->layout_x) * scale),
        .y = round((y - output->layout_y) * scale),
        .width = round(w * scale),
        .height = round(h * scale)
    };
}

/* In pixels of the output */
static struct wlr_box find_mask(struct wm_widget* widget, const struct wm_output* output){
    double x, y, w, h, mask_x, mask_y, mask_w, mask_h, scale = output->wlr_output->scale;
    wm_content_get_box(&widget->super, &x, &y, &w, &h);
    wm_content_get_mask(&widget->super, &mask_x, &mask_y, &mask_w, &mask_h);
    return (struct wlr_box){
        .x = round((x - output->layout_x + mask_x) * scale),
        .y = round((y - output->layout_y + mask_y) * scale),
        .width = round(mask_w * scale),
        .height = round(mask_h * scale)
    };
}

/* An image without alpha hides everything below, apart from its rounded corners */
static void wm_widget_add_opaque(struct wm_content* super, struct wm_output* output, pixman_region32_t* region){
    struct wm_widget* widget = wm_cast(wm_widget, super);
    if(!widget->image || !widget->image->opaque || wm_content_get_opacity(super) < 1. || (!super->lock_enabled && super->wm_server->lock_perc > 0.)) return;

    struct wlr_box box = find_box(widget, output), mask = find_mask(widget, output);
    if(!wlr_box_intersection(&box, &box, &mask)) return;
    pixman_region32_union_rect(region, region, box.x, box.y, box.width, box.height);
    int radius = ceil(wm_content_get_corner_radius(super) * output->wlr_output->scale);
    if(radius > 0) wm_subtract_corners(region, &mask, radius);
}

static void wm_widget_render(struct wm_content* super, struct wm_output* output, pixman_region32_t* output_damage, struct timespec now){
    struct wm_widget* widget = wm_cast(wm_widget, super);
    struct wlr_box box = find_box(widget, output);

    if (widget->image){
        struct wlr_box mask = find_mask(widget, output);
        double corner_radius =
            wm_content_get_corner_radius(&widget->super) * output->wlr_output->scale;

        wm_renderer_render_texture_at(
                output->wm_server->wm_renderer, output_damage,
                NULL, widget->image->wlr_texture, &box,
                wm_content_get_opacity(super), &mask, corner_radius,
                super->lock_enabled ? 0.0 : super->wm_server->lock_perc);
    }else if(widget->primitive.name){
#ifdef WM_CUSTOM_RENDERER
        wm_renderer_select_primitive_shader(output->wm_server->wm_renderer, widget->primitive.name);
        if(!wm_renderer_check_primitive_params(output->wm_server->wm_renderer, widget->primitive.n_params_int, widget->primitive.n_params_float)){
            return;
        }
        /* Usually a window is all there is within */
        if(is_border(widget)) subtract_inside(widget, &box, output_damage);
        float* params_float = widget->primitive.params_float, at_rest[REACTIVE_BORDER_N_PARAMS];
        if(output->at_rest && is_border(widget) && !isnan(widget->angle_at_rest)){
            memcpy(at_rest, params_float, widget->primitive.n_params_float * sizeof(float));
            at_rest[BORDER_ANGLE] = widget->angle_at_rest;
            params_float = at_rest;
        }
        wm_renderer_render_primitive(output->wm_server->wm_renderer, output_damage, &box,
                wm_content_get_opacity(super) * (1. - (super->lock_enabled ? 0.0 : super->wm_server->lock_perc)),
                wm_content_get_corner_radius(super) * output->wlr_output->scale,
                widget->primitive.params_int, params_float);
#endif
    }
}

static void wm_widget_printf(FILE* file, struct wm_content* super){
    struct wm_widget* widget = wm_cast(wm_widget, super);
    fprintf(file, "wm_widget (%f, %f - %f, %f)\n", widget->super.display_x, widget->super.display_y, widget->super.display_width, widget->super.display_height);
}

struct wm_content_vtable wm_widget_vtable = {
    .destroy = &wm_widget_destroy,
    .render = &wm_widget_render,
    .add_opaque = &wm_widget_add_opaque,
    .damage_output = NULL,
    .printf = &wm_widget_printf
};
