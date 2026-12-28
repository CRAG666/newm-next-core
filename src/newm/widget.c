#include <cairo.h>
#include <dlfcn.h>
#include <drm_fourcc.h>
#include <errno.h>
#include <gdk-pixbuf/gdk-pixbuf.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>
#include <wlr/util/log.h>

#include "wm/wm.h"
#include "wm/wm_composite.h"
#include "wm/wm_renderer.h"
#include "wm/wm_server.h"
#include "wm/wm_widget.h"

#include "layout.h"
#include "minmax.h"

#define FRAME (1. / 120.)

/*
 * Widgets in general
 */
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
    return (struct newm_box){ box.x + (box.w - w) / 2., box.y + (box.h - h) / 2., w, h };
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
    wm_content_set_mask(content, down.mask.x, down.mask.y, down.mask.w, down.mask.h);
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
 * Wallpaper
 */
struct decoded {
    int width, height;
    uint32_t pixels[];
};

/* Kept as long as a monitor shows it, also if the configuration is loaded again */
struct wallpaper {
    struct wl_list link; // newm_layout::wallpapers
    char* path;
    struct timespec modified;
    int width, height;
    struct wm_image* image;
    bool used;
};

static void destroy_wallpaper(struct wallpaper* wallpaper){
    wl_list_remove(&wallpaper->link);
    wm_image_release(wallpaper->image);
    free(wallpaper->path);
    free(wallpaper);
}

void newm_wallpapers_destroy(struct newm_layout* layout){
    struct wallpaper* wallpaper, *tmp;
    wl_list_for_each_safe(wallpaper, tmp, &layout->wallpapers, link) destroy_wallpaper(wallpaper);
}

/* Not linked: It brings along dozens of libraries, which only this process needs */
#define LOAD(library, function) __typeof__(function)* load_##function = (__typeof__(function)*)dlsym(library, #function)

static bool decode_image(const char* path, int max_size, int fd){
    void* library = dlopen("libgdk_pixbuf-2.0.so.0", RTLD_NOW);
    if(!library){
        wlr_log(WLR_ERROR, "Unable to load background: %s", dlerror());
        return false;
    }
    LOAD(library, gdk_pixbuf_new_from_file);
    LOAD(library, gdk_pixbuf_get_width);
    LOAD(library, gdk_pixbuf_get_height);
    LOAD(library, gdk_pixbuf_scale_simple);
    LOAD(library, gdk_pixbuf_read_pixels);
    LOAD(library, gdk_pixbuf_get_rowstride);
    LOAD(library, gdk_pixbuf_get_n_channels);

    GError* error = NULL;
    GdkPixbuf* pixbuf = load_gdk_pixbuf_new_from_file(path, &error);
    if(!pixbuf){
        wlr_log(WLR_ERROR, "Unable to load background: %s", error->message);
        return false;
    }
    int width = load_gdk_pixbuf_get_width(pixbuf), height = load_gdk_pixbuf_get_height(pixbuf);
    double shrink = max_size / (double)max(width, height);
    if(shrink < 1.){
        width = max(1, (int)(width * shrink));
        height = max(1, (int)(height * shrink));
        pixbuf = load_gdk_pixbuf_scale_simple(pixbuf, width, height, GDK_INTERP_BILINEAR);
        if(!pixbuf) return false;
    }
    size_t size = sizeof(struct decoded) + (size_t)width * height * sizeof(uint32_t);
    struct decoded* decoded = ftruncate(fd, size) ? MAP_FAILED : mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if(decoded == MAP_FAILED){
        wlr_log_errno(WLR_ERROR, "Unable to load background");
        return false;
    }
    decoded->width = width;
    decoded->height = height;
    const guint8* source = load_gdk_pixbuf_read_pixels(pixbuf);
    int stride = load_gdk_pixbuf_get_rowstride(pixbuf), channels = load_gdk_pixbuf_get_n_channels(pixbuf);
    uint32_t* target = decoded->pixels;
    for(int y=0; y<height; y++){
        const guint8* pixel = source + (size_t)y * stride;
        for(int x=0; x<width; x++, pixel += channels) *target++ = 0xff000000u | pixel[0] << 16 | pixel[1] << 8 | pixel[2];
    }
    return true;
}

/* Decoded in a process of its own: The threads and the memory of the image libraries end with it */
static bool load_wallpaper(struct wallpaper* wallpaper){
    struct wm_server* server = get_wm()->server;
    int max_size = wm_renderer_max_texture_size(server->wm_renderer);
    int fd = memfd_create("newm-background", MFD_CLOEXEC);
    pid_t pid = fd < 0 ? -1 : fork();
    if(pid == 0) _exit(decode_image(wallpaper->path, max_size, fd) ? 0 : 1);
    int status = 1;
    if(pid < 0) wlr_log_errno(WLR_ERROR, "Unable to load background");
    else while(waitpid(pid, &status, 0) < 0 && errno == EINTR);

    struct stat info;
    if(status == 0 && !fstat(fd, &info)){
        const struct decoded* decoded = mmap(NULL, info.st_size, PROT_READ, MAP_SHARED, fd, 0);
        if(decoded == MAP_FAILED) wlr_log_errno(WLR_ERROR, "Unable to load background");
        else{
            wallpaper->width = decoded->width;
            wallpaper->height = decoded->height;
            wallpaper->image = wm_image_create(server, DRM_FORMAT_ARGB8888, 4 * decoded->width, decoded->width, decoded->height, decoded->pixels);
            munmap((void*)decoded, info.st_size);
        }
    }
    if(fd >= 0) close(fd);
    return wallpaper->image;
}

static const struct wallpaper* find_wallpaper(struct newm_layout* layout, const char* path){
    struct stat info;
    if(!path) return NULL;
    if(stat(path, &info)){
        wlr_log_errno(WLR_ERROR, "Unable to load background %s", path);
        return NULL;
    }
    struct wallpaper* wallpaper;
    wl_list_for_each(wallpaper, &layout->wallpapers, link){
        if(strcmp(wallpaper->path, path) || wallpaper->modified.tv_sec != info.st_mtim.tv_sec || wallpaper->modified.tv_nsec != info.st_mtim.tv_nsec) continue;
        wallpaper->used = true;
        return wallpaper;
    }
    wallpaper = calloc(1, sizeof(struct wallpaper));
    if(!wallpaper) abort();
    wallpaper->path = strdup(path);
    wallpaper->modified = info.st_mtim;
    wallpaper->used = true;
    wl_list_insert(&layout->wallpapers, &wallpaper->link);
    if(load_wallpaper(wallpaper)) return wallpaper;
    destroy_wallpaper(wallpaper);
    return NULL;
}

/* Part of the image which is visible: Moves along with the viewpoint, in between the borders of the wall */
static struct newm_box place_background(const struct newm_widget* widget, const struct newm_state* state, const struct newm_output* output){
    double width = widget->background.width, height = widget->background.height;
    double cover = max(output->width / width, output->height / height);
    const struct newm_ws_state* ws = newm_state_workspace(state, widget->ws);
    if(widget->background.still || !ws){
        double w = ceil(width * cover), h = ceil(height * cover);
        return (struct newm_box){ (output->width - w) / 2., (output->height - h) / 2., w, h };
    }

    struct newm_extent extent = newm_state_extent(state, widget->ws);
    double ew = extent.max_i - extent.min_i + 3., eh = extent.max_j - extent.min_j + 3.;
    double vw = min(1., ws->size / ew), vh = min(1., ws->size / eh);
    double vx = max(0., min(1. - vw, (ws->i - extent.min_i + 1.) / ew)), vy = max(0., min(1. - vh, (ws->j - extent.min_j + 1.) / eh));
    double x = vx * width, y = vy * height, w = vw * width, h = vh * height;

    /* A single tile corresponds to the resolution of the output, the whole wall to the whole image */
    double tile_w = width / ew, tile_h = height / eh, min_w = output->width * output->scale, min_h = output->height * output->scale;
    if(fabs(tile_w - width) > .1 && fabs(tile_h - height) > .1 && width > min_w && height > min_h){
        double nw = width + (min_w - width) / (tile_w - width) * (w - width), nh = height + (min_h - height) / (tile_h - height) * (h - height);
        if(fabs(w - nw) >= .1 && fabs(h - nh) >= .1){
            x *= w < width ? (width - nw) / (width - w) : 0.;
            y *= h < height ? (height - nh) / (height - h) : 0.;
        }
        w = nw;
        h = nh;
    }

    /* Aspect ratio */
    if(w / h < output->width / (double)output->height){
        double cropped = output->height * w / output->width;
        y -= (cropped - h) / 2.;
        h = cropped;
    }else{
        double cropped = output->width * h / output->height;
        x -= (cropped - w) / 2.;
        w = cropped;
    }
    double shrink = min(1., min(width / w, height / h));
    w *= shrink;
    h *= shrink;
    x = min(max(0., x), width - w);
    y = min(max(0., y), height - h);

    double scale = output->width / w;
    return (struct newm_box){ -x * scale, -y * scale, ceil(width * scale), ceil(height * scale) };
}

/* Follows the actual state, a bit later */
static bool reduce_background(struct newm_widget* widget, const struct newm_state* state, struct newm_down* down){
    struct newm_layout* layout = widget->layout;
    const struct newm_output* output = newm_layout_output(layout, widget->output);
    if(layout->change && layout->change->final) state = layout->change->final;
    struct newm_box target = place_background(widget, state, output), *box = &widget->background.box;
    double opacity = widget->background.still ? 1. : state->background_opacity;

    double distance = fabs(target.x - box->x) + fabs(target.y - box->y) + fabs(target.w - box->w) + fabs(target.h - box->h) +
        1000. * fabs(opacity - widget->background.opacity);
    if(!widget->background.started || distance <= 1. || conf.background_time_scale <= 0.){
        *box = target;
        widget->background.opacity = opacity;
        widget->background.started = true;
    }else{
        double dt = layout->now - widget->background.last;
        double factor = min(1., (dt > .1 ? FRAME : dt) / conf.background_time_scale);
        box->x += (target.x - box->x) * factor;
        box->y += (target.y - box->y) * factor;
        box->w += (target.w - box->w) * factor;
        box->h += (target.h - box->h) * factor;
        widget->background.opacity += (opacity - widget->background.opacity) * factor;
        widget->damaged = true;
    }
    widget->background.last = layout->now;
    down->z_index = -10000.;
    down->opacity = widget->background.opacity;
    down->box = (struct newm_box){ output->x + box->x, output->y + box->y, box->w, box->h };
    return true;
}

static double background_depth(void){
    return min(3., max(0., conf.background_depth));
}

/* Something far away behind the wall, it moves a lot less than the windows do */
static bool reduce_depth_background(struct newm_widget* widget, const struct newm_state* state, struct newm_down* down){
    const struct newm_output* output = newm_layout_output(widget->layout, widget->output);
    const struct newm_ws_state* ws = newm_state_workspace(state, widget->ws);
    if(!ws) return false;
    double depth = background_depth(), cover = max(output->width / widget->background.width, output->height / widget->background.height);
    double zoom = (1. + .2 * depth) * (1. - .035 * depth * (1. - 1. / max(1., ws->size)));
    double w = widget->background.width * cover * zoom, h = widget->background.height * cover * zoom;

    /* The wall is endless, the wallpaper is not */
    double x = .05 * depth * tanh((ws->i + ws->size / 2. - .5) / 3.) * output->width;
    double y = .05 * depth * tanh((ws->j + ws->size / 2. - .5) / 3.) * output->height;
    down->z_index = -10000.;
    down->opacity = state->background_opacity;
    down->box = (struct newm_box){ output->x + (output->width - w) / 2. - x, output->y + (output->height - h) / 2. - y, w, h };
    return true;
}

static void create_background(struct newm_layout* layout, const struct newm_output* output, const struct newm_workspace* ws){
    const char* path = conf.background_path;
    bool anim = conf.background_anim && !ws->prevent_anim;
    const struct newm_value* background = newm_get(newm_config_output(output->name, output->description), "background");
    const struct newm_value* own_path = newm_get(background, "path");
    path = newm_type(own_path) == NEWM_BOOL && !own_path->boolean ? NULL : newm_to_string(own_path, path);
    anim = anim && newm_to_bool(newm_get(background, "anim"), true);

    const struct wallpaper* wallpaper = find_wallpaper(layout, path);
    if(!wallpaper) return;

    struct newm_widget* widget = newm_widget_create(layout, output->key, false, &layout->static_widgets,
            background_depth() > 0. ? reduce_depth_background : reduce_background);
    widget->ws = ws->handle;
    widget->background.still = !anim;
    widget->background.width = wallpaper->width;
    widget->background.height = wallpaper->height;
    wm_widget_set_image(widget->widget, wallpaper->image);
}

/*
 * All of them
 */
void newm_widgets_setup(struct newm_layout* layout){
    newm_widgets_destroy(&layout->static_widgets);

    struct wallpaper* wallpaper, *tmp;
    wl_list_for_each(wallpaper, &layout->wallpapers, link) wallpaper->used = false;
    for(size_t i=0; i<layout->n_outputs; i++){
        const struct newm_output* output = &layout->outputs[i];
        const struct newm_workspace* ws = newm_layout_workspace_at(layout, output->x, output->y);
        if(!ws) ws = &layout->workspaces[0];

        create_background(layout, output, ws);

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
    wl_list_for_each_safe(wallpaper, tmp, &layout->wallpapers, link) if(!wallpaper->used) destroy_wallpaper(wallpaper);

    if(!layout->bar_timer) layout->bar_timer = wl_event_loop_add_timer(layout->loop, handle_bar_timer, layout);
    wl_event_source_timer_update(layout->bar_timer, conf.top_bar_native || conf.bottom_bar_native ? 1000 : 0);

    newm_focus_setup(layout);
    newm_blocks_update(layout);
}

void newm_widgets_animate(struct newm_layout* layout, const struct newm_state* from, const struct newm_state* to, double duration){
    struct newm_widget* widget;
    wl_list_for_each(widget, &layout->static_widgets, group_link){
        if(widget->reduce == reduce_background){
            widget->damaged = true;
        }else if(widget->reduce == reduce_bar){
            newm_widget_animate(widget, from, to, duration, NULL);
        }else if(widget->reduce == reduce_depth_background){
            struct newm_down current = newm_down_default, next = newm_down_default;
            if(!widget->reduce(widget, from, &current) || !widget->reduce(widget, to, &next)) continue;
            struct newm_interpolation interpolation = newm_interpolate_widget(layout, widget->output, &current, &next, &(struct newm_box){ 0 }, false);
            interpolation.depth = background_depth();
            newm_anim_start(layout, &widget->anim, &interpolation, duration);
        }
    }
}
