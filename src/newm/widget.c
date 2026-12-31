#include <cairo.h>
#include <drm_fourcc.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <wlr/util/log.h>

#include "wm/wm.h"
#include "wm/wm_composite.h"
#include "wm/wm_view.h"
#include "wm/wm_renderer.h"
#include "wm/wm_server.h"
#include "wm/wm_widget.h"

#include "layout.h"
#include "minmax.h"

/*
 * Widgets in general
 */
#define SUBPIXELS 960. // Whole pixels are on this grid with the usual scales, too

static double snap(double x){
    return rint(x * SUBPIXELS) / SUBPIXELS;
}

/*
 * What stays in place while something else is animated differs by a rounding error in every frame, and would be drawn again. The
 * same place is the same number, wherever it comes from
 */
struct newm_box newm_snap(struct newm_box box){
    return (struct newm_box){ snap(box.x), snap(box.y), snap(box.w), snap(box.h) };
}

struct newm_box newm_round(struct newm_layout* layout, struct newm_box box, bool logical){
    double scale = 1.;
    if(!logical){
        double min = INFINITY;
        for(size_t i=0; i<layout->n_outputs; i++){
            const struct newm_output* o = &layout->outputs[i];
            if(o->x + o->width < box.x || box.x + box.w < o->x || o->y + o->height < box.y || box.y + box.h < o->y) continue;
            min = min(min, o->scale);
        }
        if(min > 1. && !isinf(min)) scale = min;
    }
    double w = rint(box.w * scale) / scale, h = rint(box.h * scale) / scale;
    return (struct newm_box){ snap(box.x + (box.w - w) / 2.), snap(box.y + (box.h - h) / 2.), w, h };
}

struct newm_widget* newm_widget_create(struct newm_layout* layout, int output, bool composite, struct wl_list* group,
        bool (*reduce)(struct newm_widget*, const struct newm_state*, struct newm_down*)){
    struct newm_widget* widget = calloc(1, sizeof(struct newm_widget));
    if(!widget) abort();
    widget->layout = layout;
    widget->output = output;
    widget->reduce = reduce;
    widget->damaged = true;
    if(composite){
        widget->composite = calloc(1, sizeof(struct wm_composite));
        if(!widget->composite) abort();
        wm_composite_init(widget->composite, get_wm()->server);
        widget->content = &widget->composite->super;
    }else{
        widget->widget = calloc(1, sizeof(struct wm_widget));
        if(!widget->widget) abort();
        wm_widget_init(widget->widget, get_wm()->server);
        widget->content = &widget->widget->super;
    }
    wl_list_insert(&layout->widgets, &widget->link);
    if(group) wl_list_insert(group, &widget->group_link);
    else wl_list_init(&widget->group_link);
    newm_layout_request_frame();
    return widget;
}

void newm_widget_destroy(struct newm_widget* widget){
    if(widget->finish) widget->finish(widget);
    wm_content_destroy(widget->content);
    free(widget->composite);
    free(widget->widget);
    wl_list_remove(&widget->link);
    wl_list_remove(&widget->group_link);
    free(widget);
}

void newm_widgets_destroy(struct wl_list* group){
    struct newm_widget* widget, *tmp;
    wl_list_for_each_safe(widget, tmp, group, group_link) newm_widget_destroy(widget);
}

static void* duplicate(const void* source, size_t size){
    void* copy = malloc(size ? size : 1);
    if(!copy) abort();
    if(size) memcpy(copy, source, size);
    return copy;
}

void newm_widget_primitive(struct newm_widget* widget, const char* name, size_t n_ints, const int* ints, size_t n_floats, const float* floats){
    if(widget->composite){
        wm_composite_set_type(widget->composite, name, n_ints, duplicate(ints, n_ints * sizeof(int)), n_floats, duplicate(floats, n_floats * sizeof(float)));
        return;
    }
    /* Everything below would have to be painted again */
    struct wm_widget* current = widget->widget;
    if(current->primitive.name && !strcmp(current->primitive.name, name) &&
            (size_t)current->primitive.n_params_int == n_ints && (size_t)current->primitive.n_params_float == n_floats &&
            (!n_ints || !memcmp(current->primitive.params_int, ints, n_ints * sizeof(int))) &&
            (!n_floats || !memcmp(current->primitive.params_float, floats, n_floats * sizeof(float)))) return;
    wm_widget_set_primitive(current, strdup(name), n_ints, duplicate(ints, n_ints * sizeof(int)), n_floats, duplicate(floats, n_floats * sizeof(float)));
}

void newm_widget_update(struct newm_widget* widget){
    if(!widget->damaged && !widget->anim.active) return;
    widget->damaged = false;
    widget->content->animated = widget->anim.active;

    struct newm_down down = newm_down_default;
    if(widget->anim.active){
        down = newm_anim_frame(widget->layout, &widget->anim);
        /* On its own, nobody else is going to finish it */
        if(!widget->layout->change && widget->anim.last >= widget->anim.started + widget->anim.duration){
            newm_anim_flush(&widget->anim);
            widget->damaged = true;
        }
    }else{
        if(!widget->reduce(widget, widget->layout->state, &down)) return;
        widget->anim.displayed = down;
        widget->anim.has_displayed = true;
    }
    if(widget->post) widget->post(widget, &down);

    struct wm_content* content = widget->content;
    wm_content_set_opacity(content, down.opacity);
    wm_content_set_corner_radius(content, down.corner_radius);
    struct newm_box box = newm_round(widget->layout, down.box, false);
    if(box.w >= 0. && box.h >= 0.) wm_content_set_box(content, box.x, box.y, box.w, box.h);
    struct newm_box mask = newm_snap(down.mask);
    wm_content_set_mask(content, mask.x, mask.y, mask.w, mask.h);
    wm_content_set_z_index(content, down.z_index);
    wm_content_set_lock_enabled(content, down.lock_enabled);
    wm_content_set_output(content, widget->output, NULL);
    if(down.has_workspace){
        struct newm_box ws = newm_round(widget->layout, down.workspace, true);
        wm_content_set_workspace(content, ws.x, ws.y, ws.w, ws.h);
    }else{
        wm_content_set_workspace(content, 0., 0., -1., -1.);
    }
}

void newm_widget_animate(struct newm_widget* widget, const struct newm_state* from, const struct newm_state* to, double duration, const struct newm_box* margins){
    struct newm_down current = newm_down_default, next = newm_down_default;
    if(!widget->reduce(widget, from, &current) || !widget->reduce(widget, to, &next)) return;
    struct newm_interpolation interpolation = newm_interpolate_widget(widget->layout, widget->output, &current, &next, margins, true);
    newm_anim_start(widget->layout, &widget->anim, &interpolation, duration);
    widget->content->animated = true;
}

void newm_widget_surface(struct newm_widget* widget, cairo_surface_t* surface){
    cairo_surface_flush(surface);
    wm_widget_set_pixels(widget->widget, DRM_FORMAT_ARGB8888, cairo_image_surface_get_stride(surface),
            cairo_image_surface_get_width(surface), cairo_image_surface_get_height(surface), cairo_image_surface_get_data(surface));
}

static void set_font(cairo_t* ctx, const char* font, double size){
    cairo_select_font_face(ctx, font, CAIRO_FONT_SLANT_NORMAL, CAIRO_FONT_WEIGHT_BOLD);
    cairo_set_font_size(ctx, size);
}

void newm_widget_label(struct newm_widget* widget, const char* text, const char* font, double font_size, double radius, struct newm_color color,
        const struct newm_color* text_color, double scale, double* logical_width, double* logical_height){
    double size = font_size * scale;
    cairo_text_extents_t extents;
    cairo_surface_t* surface = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, 1, 1);
    cairo_t* ctx = cairo_create(surface);
    set_font(ctx, font, size);
    cairo_text_extents(ctx, text, &extents);
    cairo_destroy(ctx);
    cairo_surface_destroy(surface);

    int width = max(1., ceil(extents.x_advance + 1.8 * size)), height = max(1., ceil(2. * size));
    *logical_width = width / scale;
    *logical_height = height / scale;

    surface = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, width, height);
    ctx = cairo_create(surface);
    double r = min(max(0., radius * scale), height / 2.);
    cairo_arc(ctx, r, r, r, M_PI, 1.5 * M_PI);
    cairo_arc(ctx, width - r, r, r, 1.5 * M_PI, 0.);
    cairo_arc(ctx, width - r, height - r, r, 0., .5 * M_PI);
    cairo_arc(ctx, r, height - r, r, .5 * M_PI, M_PI);
    cairo_close_path(ctx);
    cairo_set_source_rgba(ctx, color.r, color.g, color.b, color.a);
    cairo_fill(ctx);

    set_font(ctx, font, size);
    double x = (width - extents.x_advance) / 2., y = height / 2. + .36 * size;
    /* There might be anything behind */
    if(!text_color && color.a < .5){
        cairo_move_to(ctx, x, y);
        cairo_text_path(ctx, text);
        cairo_set_source_rgba(ctx, 0., 0., 0., .6);
        cairo_set_line_join(ctx, CAIRO_LINE_JOIN_ROUND);
        cairo_set_line_width(ctx, .16 * size);
        cairo_stroke(ctx);
    }
    if(text_color) cairo_set_source_rgba(ctx, text_color->r, text_color->g, text_color->b, text_color->a);
    else if(color.a >= .5 && .3 * color.r + .6 * color.g + .1 * color.b > .5) cairo_set_source_rgb(ctx, .06, .08, .1);
    else cairo_set_source_rgb(ctx, 1., 1., 1.);
    cairo_move_to(ctx, x, y);
    cairo_show_text(ctx, text);
    newm_widget_surface(widget, surface);
    cairo_destroy(ctx);
    cairo_surface_destroy(surface);
}

/*
 * Decorations of windows
 */
static double shadow_offset(size_t axis){
    return newm_to_number(newm_at(conf.shadow_offset, axis), axis == 0 ? 0. : 4.);
}

static bool reduce_shadow(struct newm_widget* widget, const struct newm_state* state, struct newm_down* down){
    struct newm_down view;
    newm_view_reduce(widget->view, state, &view);
    const struct newm_box* box = &view.logical_box;
    double size = conf.shadow_size;
    down->z_index = view.z_index - .02; // Below the focus border
    down->box = (struct newm_box){ box->x + shadow_offset(0) - size, box->y + shadow_offset(1) - size, box->w + 2. * size, box->h + 2. * size };
    down->opacity = box->w > 0. && box->h > 0. && !view.is_fullscreen ? view.opacity : 0.;
    down->corner_radius = view.corner_radius;
    down->has_workspace = view.has_workspace;
    down->workspace = view.workspace;
    return true;
}

static bool reduce_blur(struct newm_widget* widget, const struct newm_state* state, struct newm_down* down){
    struct newm_down view;
    newm_view_reduce(widget->view, state, &view);
    down->z_index = view.z_index - .001;
    down->box = view.logical_box;
    down->corner_radius = view.corner_radius;
    down->has_workspace = view.has_workspace;
    down->workspace = view.workspace;
    return true;
}

static bool reduce_ssd(struct newm_widget* widget, const struct newm_state* state, struct newm_down* down){
    struct newm_down view;
    newm_view_reduce(widget->view, state, &view);
    down->z_index = view.z_index + .1;
    down->box = view.logical_box;
    down->opacity = state->background_opacity;

    double scale = newm_layout_output(widget->layout, widget->output)->scale;
    struct newm_color c = newm_color(conf.ssd_color, "#BEBEBEFF");
    newm_widget_primitive(widget, "rounded_corners_border", 0, NULL, 11,
            (float[]){ c.r, c.g, c.b, c.a, c.r, c.g, c.b, c.a, 0., view.corner_radius * scale, conf.ssd_width * scale });
    return true;
}

void newm_view_validate_decorations(struct newm_view* view, int floating){
    struct newm_layout* layout = view->layout;
    bool is_window = view->panel == NEWM_PANEL_NONE && !newm_view_is_layer(view);
    if(floating < 0) floating = newm_view_is_float(view, layout->state);

    bool ssd = is_window && floating && conf.ssd_enabled && newm_view_needs_ssd(view);
    if(ssd && wl_list_empty(&view->ssds)){
        for(size_t i=0; i<layout->n_outputs; i++) newm_widget_create(layout, layout->outputs[i].key, false, &view->ssds, reduce_ssd)->view = view;
    }else if(!ssd){
        newm_widgets_destroy(&view->ssds);
    }

    /* Floating windows with their own decorations usually bring their own shadow - and menus do not want one */
    bool shadow = is_window && conf.shadow_enabled && view->rules.shadow && (!floating || newm_view_needs_ssd(view));
    if(shadow && !view->shadow){
        struct newm_color c = newm_color(conf.shadow_color, "#00000090");
        view->shadow = newm_widget_create(layout, -1, false, NULL, reduce_shadow);
        view->shadow->view = view;
        newm_widget_primitive(view->shadow, "shadow", 0, NULL, 7, (float[]){ c.r, c.g, c.b, c.a, conf.shadow_size, shadow_offset(0), shadow_offset(1) });
    }else if(!shadow && view->shadow){
        newm_widget_destroy(view->shadow);
        view->shadow = NULL;
    }

    bool blur = view->rules.blur_radius > 0 && view->rules.blur_passes > 0;
    view->wm_view->blurred = blur;
    if(blur && !view->blur){
        view->blur = newm_widget_create(layout, -1, true, NULL, reduce_blur);
        view->blur->view = view;
        newm_widget_primitive(view->blur, "blur", 2, (int[]){ view->rules.blur_radius, view->rules.blur_passes }, 0, NULL);
    }else if(!blur && view->blur){
        newm_widget_destroy(view->blur);
        view->blur = NULL;
    }
}

void newm_view_destroy_decorations(struct newm_view* view){
    newm_widgets_destroy(&view->ssds);
    if(view->shadow) newm_widget_destroy(view->shadow);
    if(view->blur) newm_widget_destroy(view->blur);
    view->shadow = view->blur = NULL;
}

void newm_view_damage_decorations(struct newm_view* view){
    struct newm_widget* ssd;
    wl_list_for_each(ssd, &view->ssds, group_link) ssd->damaged = true;
    if(view->shadow) view->shadow->damaged = true;
    if(view->blur) view->blur->damaged = true;
}

/*
 * Rounded corners of the outputs
 */
static bool reduce_corner(struct newm_widget* widget, const struct newm_state* state, struct newm_down* down){
    const struct newm_output* output = newm_layout_output(widget->layout, widget->output);
    double r = conf.corner_radius;
    down->z_index = 100000.;
    down->box = (struct newm_box){
        output->x + (widget->corner.left ? 0. : output->width - r), output->y + (widget->corner.top ? 0. : output->height - r), r, r
    };
    return true;
}

/*
 * Bars
 */
static bool reduce_bar(struct newm_widget* widget, const struct newm_state* state, struct newm_down* down){
    const struct newm_output* output = newm_layout_output(widget->layout, widget->output);
    const struct newm_ws_state* ws = newm_state_workspace(state, widget->ws);
    down->z_index = 1000.;
    if(!ws) return true;
    if(widget->bar.bottom){
        down->box = (struct newm_box){ output->x, output->y + output->height - ws->bottom_bar_dy * conf.bottom_bar_height, output->width, conf.bottom_bar_height };
    }else{
        down->box = (struct newm_box){ output->x, output->y + (ws->top_bar_dy - 1.) * conf.top_bar_height, output->width, conf.top_bar_height };
    }
    return true;
}

static void finish_bar(struct newm_widget* widget){
    free(widget->bar.texts);
}

static void render_bar(struct newm_widget* widget){
    bool bottom = widget->bar.bottom;
    struct newm_value* source = bottom ? conf.bottom_bar_texts : conf.top_bar_texts;
    struct newm_value* texts = newm_type(source) == NEWM_FUNCTION ? newm_call(source, 0, NULL) : newm_ref(source);
    size_t n = newm_length(texts);

    /* Most of the time nothing has changed since the last second */
    size_t size = 1;
    for(size_t i=0; i<n; i++) size += strlen(newm_to_string(newm_at(texts, i), "")) + 1;
    char* all = malloc(size), *at = all;
    if(!all) abort();
    for(size_t i=0; i<n; i++) at = stpcpy(stpcpy(at, newm_to_string(newm_at(texts, i), "")), "\n");
    *at = 0;
    if(widget->bar.texts && !strcmp(widget->bar.texts, all)){
        free(all);
        newm_unref(texts);
        return;
    }
    free(widget->bar.texts);
    widget->bar.texts = all;

    const struct newm_output* output = newm_layout_output(widget->layout, widget->output);
    int width = max(1., output->scale * output->width), height = max(1., output->scale * (bottom ? conf.bottom_bar_height : conf.top_bar_height));
    cairo_surface_t* surface = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, width, height);
    cairo_t* ctx = cairo_create(surface);
    cairo_set_source_rgba(ctx, 0., 0., 0., .7);
    cairo_paint(ctx);
    cairo_select_font_face(ctx, bottom ? conf.bottom_bar_font : conf.top_bar_font, CAIRO_FONT_SLANT_NORMAL, CAIRO_FONT_WEIGHT_NORMAL);
    cairo_set_font_size(ctx, output->scale * (bottom ? conf.bottom_bar_font_size : conf.top_bar_font_size));
    cairo_set_source_rgb(ctx, 1., 1., 1.);

    cairo_text_extents_t line, extents;
    cairo_text_extents(ctx, "pA", &line);
    double free_width = width;
    for(size_t i=0; i<n; i++){
        cairo_text_extents(ctx, newm_to_string(newm_at(texts, i), ""), &extents);
        free_width -= extents.x_advance;
    }
    double spacing = n ? free_width / n : 0., x = spacing / 2.;
    for(size_t i=0; i<n; i++){
        const char* text = newm_to_string(newm_at(texts, i), "");
        cairo_text_extents(ctx, text, &extents);
        cairo_move_to(ctx, x, height / 2. - line.height / 2. - line.y_bearing);
        cairo_show_text(ctx, text);
        x += extents.x_advance + spacing;
    }
    newm_widget_surface(widget, surface);
    cairo_destroy(ctx);
    cairo_surface_destroy(surface);
    newm_unref(texts);
}

static int handle_bar_timer(void* data){
    struct newm_layout* layout = data;
    struct newm_widget* widget;
    wl_list_for_each(widget, &layout->static_widgets, group_link) if(widget->reduce == reduce_bar) render_bar(widget);
    wl_event_source_timer_update(layout->bar_timer, 1000);
    return 0;
}

/*
 * All of them
 */
void newm_widgets_setup(struct newm_layout* layout){
    newm_widgets_destroy(&layout->static_widgets);
    newm_backgrounds_setup(layout);
    for(size_t i=0; i<layout->n_outputs; i++){
        const struct newm_output* output = &layout->outputs[i];
        const struct newm_workspace* ws = newm_layout_workspace_at(layout, output->x, output->y);
        if(!ws) ws = &layout->workspaces[0];

        float radius = rint(output->scale * conf.corner_radius);
        for(int corner=0; corner<4 && radius > 0.f; corner++){
            struct newm_widget* widget = newm_widget_create(layout, output->key, false, &layout->static_widgets, reduce_corner);
            widget->corner.left = corner & 1;
            widget->corner.top = corner & 2;
            newm_widget_primitive(widget, "corner", 1, &corner, 4, (float[]){ radius, 0., 0., 0. });
        }

        for(int bottom=0; bottom<2; bottom++){
            if(!(bottom ? conf.bottom_bar_native : conf.top_bar_native)) continue;
            struct newm_widget* widget = newm_widget_create(layout, output->key, false, &layout->static_widgets, reduce_bar);
            widget->ws = ws->handle;
            widget->bar.bottom = bottom;
            widget->finish = finish_bar;
            render_bar(widget);
        }
    }

    if(!layout->bar_timer) layout->bar_timer = wl_event_loop_add_timer(layout->loop, handle_bar_timer, layout);
    wl_event_source_timer_update(layout->bar_timer, conf.top_bar_native || conf.bottom_bar_native ? 1000 : 0);

    newm_focus_setup(layout);
    newm_blocks_update(layout);
}

void newm_widgets_animate(struct newm_layout* layout, const struct newm_state* from, const struct newm_state* to, double duration){
    newm_backgrounds_animate(layout, from, to, duration);
    struct newm_widget* widget;
    wl_list_for_each(widget, &layout->static_widgets, group_link) if(widget->reduce == reduce_bar) newm_widget_animate(widget, from, to, duration, NULL);
}
