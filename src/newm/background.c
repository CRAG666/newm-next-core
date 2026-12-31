#include <dlfcn.h>
#include <drm_fourcc.h>
#include <errno.h>
#include <gdk-pixbuf/gdk-pixbuf.h>
#include <math.h>
#include <signal.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/pidfd.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>
#include <wlr/util/log.h>

#include "wm/wm.h"
#include "wm/wm_renderer.h"
#include "wm/wm_server.h"
#include "wm/wm_widget.h"

#include "layout.h"
#include "minmax.h"

/*
 * Wallpapers: Loaded without waiting for them, a new one appears above the old one
 */
#define FRAME (1. / 120.)
#define Z_INDEX -10000.
#define NICE 10

struct size {
    int width, height; // 0 for as large as it is
    bool crop;
    bool centered; // Its middle stays where it is, by whole pixels
};

struct decoded {
    int width, height;
    uint32_t pixels[];
};

/* Kept as long as a monitor shows it, also if the configuration is loaded again */
struct wallpaper {
    struct wl_list link; // newm_layout::wallpapers
    struct newm_layout* layout;
    uint64_t id;
    char* path;
    struct stat info;
    struct size wanted;
    bool used;

    pid_t pid; // Decodes it, 0 if there is none
    int fd;
    struct wl_event_source* source;

    int width, height;
    struct wm_image* image; // NULL if it is not loaded yet, or failed to
};

static double background_depth(void){
    return min(3., max(0., conf.background_depth));
}

/* The further away the windows are, the smaller it is */
static double depth_zoom(double depth, double size){
    return (1. + .2 * depth) * (1. - .035 * depth * (1. - 1. / max(1., size)));
}

/*
 * Loading
 */
/* Not linked: It brings along dozens of libraries, which only this process needs */
#define LOAD(library, function) __typeof__(function)* load_##function = (__typeof__(function)*)dlsym(library, #function)

static bool decode_image(const char* path, const struct size* wanted, int max_size, int fd){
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
    if(wanted->width > 0) shrink = min(shrink, max(wanted->width / (double)width, wanted->height / (double)height));
    if(shrink < 1.){
        width = max(1, (int)rint(width * shrink));
        height = max(1, (int)rint(height * shrink));
        pixbuf = load_gdk_pixbuf_scale_simple(pixbuf, width, height, GDK_INTERP_BILINEAR);
        if(!pixbuf) return false;
    }
    /* What nobody is going to see. Each pixel is one of the monitor then */
    int left = 0, top = 0;
    if(wanted->crop && width >= wanted->width && height >= wanted->height){
        int spare_x = width - wanted->width, spare_y = height - wanted->height;
        if(wanted->centered){
            spare_x -= spare_x % 2;
            spare_y -= spare_y % 2;
        }
        left = spare_x / 2;
        top = spare_y / 2;
        width -= spare_x;
        height -= spare_y;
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
        const guint8* pixel = source + (size_t)(top + y) * stride + left * channels;
        for(int x=0; x<width; x++, pixel += channels) *target++ = 0xff000000u | pixel[0] << 16 | pixel[1] << 8 | pixel[2];
    }
    return true;
}

/* Killed if it is not needed anymore */
static int finish_decoding(struct wallpaper* wallpaper){
    int status = 1;
    while(waitpid(wallpaper->pid, &status, 0) < 0 && errno == EINTR);
    wallpaper->pid = 0;
    if(wallpaper->source) wl_event_source_remove(wallpaper->source);
    wallpaper->source = NULL;
    return status;
}

static void destroy_wallpaper(struct wallpaper* wallpaper){
    if(wallpaper->pid){
        kill(wallpaper->pid, SIGKILL);
        finish_decoding(wallpaper);
        close(wallpaper->fd);
    }
    wl_list_remove(&wallpaper->link);
    wm_image_release(wallpaper->image);
    free(wallpaper->path);
    free(wallpaper);
}

static int handle_decoded(int pidfd, uint32_t mask, void* data){
    struct wallpaper* wallpaper = data;
    int status = finish_decoding(wallpaper);
    struct stat info;
    if(status == 0 && !fstat(wallpaper->fd, &info)){
        const struct decoded* decoded = mmap(NULL, info.st_size, PROT_READ, MAP_SHARED | MAP_POPULATE, wallpaper->fd, 0);
        if(decoded == MAP_FAILED) wlr_log_errno(WLR_ERROR, "Unable to load background");
        else{
            wallpaper->width = decoded->width;
            wallpaper->height = decoded->height;
            wallpaper->image = wm_image_create(get_wm()->server, DRM_FORMAT_XRGB8888, 4 * decoded->width, decoded->width, decoded->height, decoded->pixels);
            munmap((void*)decoded, info.st_size);
        }
    }
    close(wallpaper->fd);
    if(wallpaper->image) newm_backgrounds_setup(wallpaper->layout);
    return 0;
}

/* In a process of its own: The threads and the memory of the image libraries end with it */
static bool start_decoding(struct wallpaper* wallpaper){
    int max_size = wm_renderer_max_texture_size(get_wm()->server->wm_renderer);
    wallpaper->fd = memfd_create("newm-background", MFD_CLOEXEC);
    if(wallpaper->fd < 0) return false;
    pid_t pid = fork();
    if(pid == 0){
        if(nice(NICE) == -1) wlr_log_errno(WLR_DEBUG, "Unable to lower the priority");
        _exit(decode_image(wallpaper->path, &wallpaper->wanted, max_size, wallpaper->fd) ? 0 : 1);
    }
    int exited = pid < 0 ? -1 : pidfd_open(pid, 0);
    if(exited >= 0){
        wallpaper->pid = pid;
        /* Duplicates it */
        wallpaper->source = wl_event_loop_add_fd(wallpaper->layout->loop, exited, WL_EVENT_READABLE, handle_decoded, wallpaper);
        close(exited);
        return true;
    }
    if(pid > 0){
        kill(pid, SIGKILL);
        waitpid(pid, NULL, 0);
    }
    close(wallpaper->fd);
    return false;
}

static bool is_same_file(const struct stat* a, const struct stat* b){
    return a->st_dev == b->st_dev && a->st_ino == b->st_ino && a->st_mtim.tv_sec == b->st_mtim.tv_sec && a->st_mtim.tv_nsec == b->st_mtim.tv_nsec;
}

static const struct wallpaper* find_wallpaper(struct newm_layout* layout, const char* path, const struct size* wanted){
    struct stat info;
    if(!path) return NULL;
    if(stat(path, &info)){
        wlr_log_errno(WLR_ERROR, "Unable to load background %s", path);
        return NULL;
    }
    struct wallpaper* wallpaper;
    wl_list_for_each(wallpaper, &layout->wallpapers, link){
        if(!is_same_file(&wallpaper->info, &info)) continue;
        if(wallpaper->wanted.width != wanted->width || wallpaper->wanted.height != wanted->height || wallpaper->wanted.crop != wanted->crop ||
                wallpaper->wanted.centered != wanted->centered) continue;
        wallpaper->used = true;
        return wallpaper;
    }
    wallpaper = calloc(1, sizeof(struct wallpaper));
    if(!wallpaper) abort();
    static uint64_t last_id = 0;
    *wallpaper = (struct wallpaper){ .layout = layout, .id = ++last_id, .path = strdup(path), .info = info, .wanted = *wanted, .used = true };
    wl_list_insert(&layout->wallpapers, &wallpaper->link);
    if(!start_decoding(wallpaper)) wlr_log_errno(WLR_ERROR, "Unable to load background");
    return wallpaper;
}

/*
 * What is displayed
 */
static double progress(const struct newm_widget* widget){
    if(conf.background_transition_time <= 0.) return 1.;
    if(!widget->background.appeared) return 0.;
    double at = min(1., max(0., (widget->layout->now - widget->background.appeared) / conf.background_transition_time));
    return at * at * (3. - 2. * at);
}

static void appear(struct newm_widget* widget, struct newm_down* down){
    const struct newm_output* output = newm_layout_output(widget->layout, widget->output);
    if(!widget->background.appeared) widget->background.appeared = widget->layout->now;
    double at = progress(widget);
    down->z_index = Z_INDEX + widget->background.order;
    if(at >= 1.) return;
    widget->damaged = true;
    if(!conf.background_transition || strcmp(conf.background_transition, "grow")){
        down->opacity *= at;
        return;
    }
    double radius = at * hypot(output->width, output->height) / 2.;
    double x = output->x + output->width / 2. - down->box.x, y = output->y + output->height / 2. - down->box.y;
    down->mask = (struct newm_box){ x - radius, y - radius, 2. * radius, 2. * radius };
    down->corner_radius = radius;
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
    down->opacity = widget->background.opacity;
    down->box = (struct newm_box){ output->x + box->x, output->y + box->y, box->w, box->h };
    return true;
}

/* Something far away behind the wall, it moves a lot less than the windows do */
static bool reduce_depth_background(struct newm_widget* widget, const struct newm_state* state, struct newm_down* down){
    const struct newm_output* output = newm_layout_output(widget->layout, widget->output);
    const struct newm_ws_state* ws = newm_state_workspace(state, widget->ws);
    if(!ws) return false;
    double depth = background_depth(), cover = max(output->width / widget->background.width, output->height / widget->background.height);
    double zoom = depth_zoom(depth, ws->size), usual = depth_zoom(depth, NEWM_WS_SIZE) * output->scale;
    /* Prepared for the usual size, up to rounding: Each pixel is one of the monitor then */
    if(fabs(cover * usual - 1.) * max(widget->background.width, widget->background.height) < 2.) cover = 1. / usual;
    double w = widget->background.width * cover * zoom, h = widget->background.height * cover * zoom;

    /* The wall is endless, the wallpaper is not */
    double x = .05 * depth * tanh((ws->i + ws->size / 2. - .5) / 3.) * output->width;
    double y = .05 * depth * tanh((ws->j + ws->size / 2. - .5) / 3.) * output->height;
    down->opacity = state->background_opacity;
    down->box = (struct newm_box){ output->x + (output->width - w) / 2. - x, output->y + (output->height - h) / 2. - y, w, h };
    return true;
}

/* The latest one is the first */
static struct newm_widget* find_background(struct newm_layout* layout, int output){
    struct newm_widget* widget;
    wl_list_for_each(widget, &layout->backgrounds, group_link) if(widget->output == output) return widget;
    return NULL;
}

static void show_background(struct newm_layout* layout, const struct newm_output* output){
    const struct newm_workspace* ws = newm_layout_workspace_at(layout, output->x, output->y);
    if(!ws) ws = &layout->workspaces[0];
    const char* path = conf.background_path;
    bool anim = conf.background_anim && !ws->prevent_anim;
    const struct newm_value* background = newm_get(newm_config_output(output->name, output->description), "background");
    const struct newm_value* own_path = newm_get(background, "path");
    path = newm_type(own_path) == NEWM_BOOL && !own_path->boolean ? NULL : newm_to_string(own_path, path);
    anim = anim && newm_to_bool(newm_get(background, "anim"), true);

    double depth = background_depth(), pixels = output->scale * depth_zoom(depth, NEWM_WS_SIZE);
    struct size wanted = { 0 };
    /* Far away it moves by the same share of the monitor in both directions, so it does not have to be of another shape */
    if(depth > 0. || !anim) wanted = (struct size){ rint(output->width * pixels), rint(output->height * pixels), .crop = true, .centered = depth > 0. };

    const struct wallpaper* wallpaper = find_wallpaper(layout, path, &wanted);
    struct newm_widget* current = find_background(layout, output->key);
    if(!wallpaper){
        for(; current; current = find_background(layout, output->key)) newm_widget_destroy(current);
        return;
    }
    if(current) current->ws = ws->handle;
    if(!wallpaper->image || (current && current->background.id == wallpaper->id)) return;

    struct newm_widget* widget = newm_widget_create(layout, output->key, false, &layout->backgrounds, depth > 0. ? reduce_depth_background : reduce_background);
    widget->post = appear;
    widget->ws = ws->handle;
    widget->background.id = wallpaper->id;
    widget->background.order = current ? current->background.order + 1 : 0;
    widget->background.still = !anim;
    widget->background.width = wallpaper->width;
    widget->background.height = wallpaper->height;
    wm_widget_set_image(widget->widget, wallpaper->image);
    newm_layout_schedule_tick(layout, 0.);
}

void newm_backgrounds_setup(struct newm_layout* layout){
    struct newm_widget* widget, *tmp_widget;
    wl_list_for_each_safe(widget, tmp_widget, &layout->backgrounds, group_link) if(!newm_layout_output(layout, widget->output)) newm_widget_destroy(widget);

    struct wallpaper* wallpaper, *tmp;
    wl_list_for_each(wallpaper, &layout->wallpapers, link) wallpaper->used = false;
    for(size_t i=0; i<layout->n_outputs; i++) show_background(layout, &layout->outputs[i]);
    wl_list_for_each_safe(wallpaper, tmp, &layout->wallpapers, link) if(!wallpaper->used) destroy_wallpaper(wallpaper);
}

bool newm_backgrounds_tick(struct newm_layout* layout){
    bool appearing = false;
    struct newm_widget* widget;
    wl_list_for_each(widget, &layout->backgrounds, group_link){
        if(progress(widget) < 1.){
            appearing = true;
            continue;
        }
        /* Covers the ones before */
        struct newm_widget* before = wl_container_of(widget->group_link.next, before, group_link), *next;
        for(; &before->group_link != &layout->backgrounds; before = next){
            next = wl_container_of(before->group_link.next, next, group_link);
            if(before->output == widget->output) newm_widget_destroy(before);
        }
    }
    return appearing;
}

void newm_backgrounds_animate(struct newm_layout* layout, const struct newm_state* from, const struct newm_state* to, double duration){
    struct newm_widget* widget;
    wl_list_for_each(widget, &layout->backgrounds, group_link){
        widget->damaged = true;
        if(widget->reduce != reduce_depth_background) continue;
        struct newm_down current = newm_down_default, next = newm_down_default;
        if(!widget->reduce(widget, from, &current) || !widget->reduce(widget, to, &next)) continue;
        struct newm_interpolation interpolation = newm_interpolate_widget(layout, widget->output, &current, &next, &(struct newm_box){ 0 }, false);
        interpolation.depth = background_depth();
        newm_anim_start(layout, &widget->anim, &interpolation, duration);
    }
}

void newm_backgrounds_destroy(struct newm_layout* layout){
    newm_widgets_destroy(&layout->backgrounds);
    struct wallpaper* wallpaper, *tmp;
    wl_list_for_each_safe(wallpaper, tmp, &layout->wallpapers, link) destroy_wallpaper(wallpaper);
}
