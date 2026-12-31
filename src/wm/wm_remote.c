#define _GNU_SOURCE

#include <drm_fourcc.h>
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <linux/input-event-codes.h>
#include <math.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <wlr/interfaces/wlr_keyboard.h>
#include <wlr/render/allocator.h>
#include <wlr/render/drm_format_set.h>
#include <wlr/render/wlr_renderer.h>
#include <wlr/types/wlr_compositor.h>
#include <wlr/types/wlr_data_device.h>
#include <wlr/util/transform.h>
#include <xkbcommon/xkbcommon.h>

#include "wm/wm_keyboard.h"
#include "wm/wm_layout.h"
#include "wm/wm_output.h"
#include "wm/wm_protocols.h"
#include "wm/wm_remote.h"
#include "wm/wm_renderer.h"
#include "wm/wm_seat.h"
#include "wm/wm_server.h"
#include "wm/wm_session_lock.h"
#include "wm/wm_util.h"
#include "wm/wm_view.h"
#include "wm/wm_view_layer.h"
#include "wm/wm.h"

#define MAX_CLICKS 3
#define SCROLL_STEP 15. // Of a wheel, as libinput has it
#define SCROLL_STEP_V120 120
#define MAX_SIDE 16384
#define STRIPE_HEIGHT 64
#define LOOK_MSEC 1000. // Between looking at a window out of sight, so that it still belongs together
#define MAX_HELD 8

/*
 * Keys which nobody has a name for, characters missing on the keyboard are put there. With a name, as F13, some programs look at the
 * key instead of the character. All of them exist for X11 as well, i.e. are < 256
 */
static const xkb_keycode_t spare_keycodes[] = { 147, 149, 153, 154, 155, 156, 157, 159, 161, 162, 165, 168 };
#define N_SPARE (sizeof(spare_keycodes) / sizeof(spare_keycodes[0]))
#define KEYCODE_OFFSET 8 // xkb - evdev

static bool fail(char** message, const char* format, ...) __attribute__((format(printf, 2, 3)));
static bool fail(char** message, const char* format, ...){
    va_list args;
    va_start(args, format);
    if(vasprintf(message, format, args) < 0) *message = NULL;
    va_end(args);
    return false;
}

static bool parse(const char* string, double* number){
    char* end;
    *number = strtod(string, &end);
    return end != string && !*end && isfinite(*number) && fabs(*number) < 1e6;
}

static bool is_locked(struct wm_server* server){
    return server->wm_session_lock->active || wm_server_is_locked(server);
}

static uint32_t now_msec(struct timespec* now){
    clock_gettime(CLOCK_MONOTONIC, now);
    return now->tv_sec * 1000 + now->tv_nsec / 1000000;
}

/*
 * Pictures
 */
static struct wlr_buffer* create_buffer(struct wm_server* server, int width, int height){
    const struct wlr_drm_format_set* formats = wlr_renderer_get_texture_formats(server->wm_renderer->wlr_renderer, server->wlr_allocator->buffer_caps);
    const struct wlr_drm_format* format = formats ? wlr_drm_format_set_get(formats, DRM_FORMAT_ARGB8888) : NULL;
    return format ? wlr_allocator_create_buffer(server->wlr_allocator, width, height, format) : NULL;
}

/* In stripes, as a whole picture is several MB */
static bool write_pixels(struct wm_server* server, struct wlr_buffer* buffer, const char* path, char** message){
    size_t stride = 4 * (size_t)buffer->width;
    void* pixels = malloc(stride * STRIPE_HEIGHT);
    struct wlr_texture* texture = wlr_texture_from_buffer(server->wm_renderer->wlr_renderer, buffer);
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
    bool success = fd >= 0 || fail(message, "Could not write %s: %s", path, strerror(errno));
    for(int y=0; success && y<buffer->height; y+=STRIPE_HEIGHT){
        int height = buffer->height - y < STRIPE_HEIGHT ? buffer->height - y : STRIPE_HEIGHT;
        success = (pixels && texture && wlr_texture_read_pixels(texture, &(struct wlr_texture_read_pixels_options){
            .data = pixels, .format = DRM_FORMAT_ARGB8888, .stride = stride, .src_box = { .y = y, .width = buffer->width, .height = height }
        })) || fail(message, "Could not read the pixels");
        for(size_t written=0; success && written<stride * height;){
            ssize_t n = write(fd, (char*)pixels + written, stride * height - written);
            if(n < 0) success = fail(message, "Could not write %s: %s", path, strerror(errno));
            else written += n;
        }
    }
    if(fd >= 0) close(fd);
    wlr_texture_destroy(texture);
    free(pixels);
    return success;
}

struct picture {
    struct wlr_fbox part;
    double scale;
};

/* argv: WM_REMOTE_CAPTURE, width and height are what the longest side is about, there may be more to be seen */
static bool parse_capture(size_t argc, const char** argv, double width, double height, double total_width, double total_height, struct picture* picture, char** message){
    double longest = 0., scale = 1., x, y, part_width, part_height;
    if((argc != 1 && argc != 2 && argc != 6 && argc != 7) || (argc > 1 && (!parse(argv[1], &longest) || longest < 0.))) return fail(message, "Expected capture " WM_REMOTE_CAPTURE);
    picture->part = (struct wlr_fbox){ .width = total_width, .height = total_height };
    if(argc >= 6){
        if(!parse(argv[2], &x) || !parse(argv[3], &y) || !parse(argv[4], &part_width) || !parse(argv[5], &part_height) ||
                (argc == 7 && (!parse(argv[6], &scale) || scale <= 0.))) return fail(message, "Expected capture " WM_REMOTE_CAPTURE);
        picture->part.x = fmax(0., floor(x));
        picture->part.y = fmax(0., floor(y));
        width = picture->part.width = fmin(total_width, ceil(x + part_width)) - picture->part.x;
        height = picture->part.height = fmin(total_height, ceil(y + part_height)) - picture->part.y;
    }
    if(width < 1. || height < 1. || width > MAX_SIDE || height > MAX_SIDE) return fail(message, "There is nothing to be seen");
    picture->scale = longest > 0. ? fmin(scale, longest / fmax(width, height)) : scale;
    return true;
}

static int scaled(double size, double scale){
    return fmax(1., fmin(MAX_SIDE, round(size * scale)));
}

static bool tell_size(int width, int height, char** message){
    return asprintf(message, "%dx%d", width, height) >= 0;
}

struct capture {
    struct wm_renderer* renderer;
    struct wlr_render_pass* pass; // NULL while measuring
    int offset_x, offset_y;
    double width, height, scale;
    struct timespec now;
};

/* Popups may be larger. What is left or above of the window is cut, in order to not move the coordinates */
static void measure_surface(struct wlr_surface* surface, int sx, int sy, bool constrained, void* data){
    struct capture* capture = data;
    if(constrained || !wlr_surface_get_texture(surface)) return;
    capture->width = fmax(capture->width, sx - capture->offset_x + surface->current.width);
    capture->height = fmax(capture->height, sy - capture->offset_y + surface->current.height);
}

static void capture_surface(struct wlr_surface* surface, int sx, int sy, bool constrained, void* data){
    struct capture* capture = data;
    struct wlr_texture* texture = wlr_surface_get_texture(surface);
    if(!texture) return;

    double x = (sx - capture->offset_x) * capture->scale, y = (sy - capture->offset_y) * capture->scale;
    struct wlr_render_texture_options options = {
        .texture = texture,
        .dst_box = { .x = round(x), .y = round(y),
            .width = round(x + surface->current.width * capture->scale) - round(x),
            .height = round(y + surface->current.height * capture->scale) - round(y) },
        .transform = wlr_output_transform_invert(surface->current.transform),
        .filter_mode = WLR_SCALE_FILTER_BILINEAR
    };
    wlr_surface_get_buffer_source_box(surface, &options.src_box);
    if(options.dst_box.width > 0 && options.dst_box.height > 0){
        wm_renderer_sync_surface(capture->renderer, surface, &options);
        wlr_render_pass_add_texture(capture->pass, &options);
    }

    /* Out of sight, clients do not draw anything new without */
    wlr_surface_send_frame_done(surface, &capture->now);
}

static bool capture_view(struct wm_view* view, size_t argc, const char** argv, char** message){
    struct wm_server* server = view->super.wm_server;
    int width, height;
    struct capture capture = { .renderer = server->wm_renderer };
    wm_view_get_size(view, &width, &height);
    wm_view_get_offset(view, &capture.offset_x, &capture.offset_y);
    capture.width = width;
    capture.height = height;
    now_msec(&capture.now);
    wm_view_for_each_surface(view, measure_surface, &capture);
    struct picture picture;
    if(!parse_capture(argc, argv, width, height, capture.width, capture.height, &picture, message)) return false;
    capture.scale = picture.scale;
    capture.offset_x += picture.part.x;
    capture.offset_y += picture.part.y;

    struct wlr_buffer* buffer = create_buffer(server, scaled(picture.part.width, picture.scale), scaled(picture.part.height, picture.scale));
    capture.pass = buffer ? wm_renderer_begin_pass(server->wm_renderer, buffer) : NULL;
    if(!capture.pass){
        wlr_buffer_drop(buffer);
        return fail(message, "Could not render the window");
    }
    wlr_render_pass_add_rect(capture.pass, &(struct wlr_render_rect_options){
        .box = { .width = buffer->width, .height = buffer->height }, .blend_mode = WLR_RENDER_BLEND_MODE_NONE });
    wm_view_for_each_surface(view, capture_surface, &capture);
    bool success = wm_renderer_submit_pass(server->wm_renderer, capture.pass) ? write_pixels(server, buffer, argv[0], message) : fail(message, "Could not render the window");
    if(success) success = tell_size(buffer->width, buffer->height, message);
    wlr_buffer_drop(buffer);
    return success;
}

/* The part of what has been rendered, upright */
static struct wlr_buffer* scale_screen(struct wm_output* output, struct wlr_buffer* screen, int width, int height, const struct picture* picture){
    struct wlr_renderer* renderer = output->wm_server->wm_renderer->wlr_renderer;
    enum wl_output_transform transform = wlr_output_transform_invert(output->wlr_output->transform);
    struct wlr_buffer* scaled_down = create_buffer(output->wm_server, scaled(picture->part.width, picture->scale), scaled(picture->part.height, picture->scale));
    struct wlr_texture* texture = scaled_down ? wlr_texture_from_buffer(renderer, screen) : NULL;
    struct wlr_render_pass* pass = texture ? wlr_renderer_begin_buffer_pass(renderer, scaled_down, NULL) : NULL;
    bool success = false;
    if(pass){
        struct wlr_render_texture_options options = {
            .texture = texture,
            .dst_box = { .width = scaled_down->width, .height = scaled_down->height },
            .transform = transform,
            .filter_mode = WLR_SCALE_FILTER_BILINEAR,
            .blend_mode = WLR_RENDER_BLEND_MODE_NONE
        };
        wlr_fbox_transform(&options.src_box, &picture->part, transform, width, height);
        wlr_render_pass_add_texture(pass, &options);
        success = wlr_render_pass_submit(pass);
    }
    wlr_texture_destroy(texture);
    if(success) return scaled_down;
    wlr_buffer_drop(scaled_down);
    return NULL;
}

bool wm_remote_capture_output(struct wm_output* output, size_t argc, const char** argv, char** message){
    struct wm_server* server = output->wm_server;
    int width, height;
    struct picture picture;
    wlr_output_transformed_resolution(output->wlr_output, &width, &height);
    if(!output->wlr_output->enabled) return fail(message, "%s is turned off", output->wlr_output->name);
    if(!parse_capture(argc, argv, width, height, width, height, &picture, message)) return false;

    struct wlr_buffer* screen = create_buffer(server, output->wlr_output->width, output->wlr_output->height);
    bool as_it_is = output->wlr_output->transform == WL_OUTPUT_TRANSFORM_NORMAL && picture.scale == 1. && picture.part.width == width && picture.part.height == height;
    struct wlr_buffer* buffer = screen && wm_output_render_to(output, screen, argc > 1) ? as_it_is ? wlr_buffer_lock(screen) : scale_screen(output, screen, width, height, &picture) : NULL;
    wlr_buffer_drop(screen);
    if(!buffer) return fail(message, "Could not render %s", output->wlr_output->name);
    bool success = write_pixels(server, buffer, argv[0], message) && tell_size(buffer->width, buffer->height, message);
    if(as_it_is) wlr_buffer_unlock(buffer);
    else wlr_buffer_drop(buffer);
    return success;
}

/*
 * Whether it is worth taking a picture yet: Milliseconds since something has changed
 */
static bool describe_rest(double changed_msec, char** message){
    return asprintf(message, "%.0f", fmin(1e6, wm_now_msec() - changed_msec)) >= 0;
}

static void send_frame_done(struct wlr_surface* surface, int sx, int sy, bool constrained, void* data){
    wlr_surface_send_frame_done(surface, data);
}

static bool is_animated(struct wm_server* server){
    struct wm_content* content;
    wl_list_for_each(content, &server->wm_contents, link) if(content->animated) return true;
    return false;
}

static bool tell_rest(struct wm_view* view, char** message){
    if(!wm_view_is_in_sight(view)){
        /* What it shows is old, clients do not draw without being asked to */
        double now = wm_now_msec();
        if(now - view->looked_at_msec > LOOK_MSEC) view->changed_msec = now;
        view->looked_at_msec = now;
        struct timespec when;
        now_msec(&when);
        wm_view_for_each_surface(view, send_frame_done, &when);
    }
    return describe_rest(view->super.animated ? wm_now_msec() : view->changed_msec, message);
}

/*
 * Pointer. The one of the user stays where it is
 */
static struct { double x, y; } grab_offset; // Window -> surface which has been pressed

static bool move_pointer(struct wm_view* view, double x, double y, uint32_t time_msec, char** message){
    struct wm_server* server = view->super.wm_server;
    struct wlr_seat* seat = server->wm_seat->wlr_seat;
    int offset_x, offset_y;
    wm_view_get_offset(view, &offset_x, &offset_y);

    double sx = x + grab_offset.x, sy = y + grab_offset.y;
    if(seat->pointer_state.button_count == 0 || seat->drag || !seat->pointer_state.focused_surface){
        struct wlr_surface* surface = wm_view_surface_at(view, x + offset_x, y + offset_y, &sx, &sy);
        if(!surface) return fail(message, "The window has nothing there");
        wlr_seat_pointer_notify_enter(seat, surface, sx, sy);
        grab_offset.x = sx - x;
        grab_offset.y = sy - y;
    }
    wlr_seat_pointer_notify_motion(seat, time_msec, sx, sy);
    return true;
}

static bool parse_button(const char* name, uint32_t* button){
    if(!strcmp(name, "left")) *button = BTN_LEFT;
    else if(!strcmp(name, "right")) *button = BTN_RIGHT;
    else if(!strcmp(name, "middle")) *button = BTN_MIDDLE;
    else return false;
    return true;
}

static bool use_pointer(struct wm_view* view, size_t argc, const char** argv, char** message){
    struct wlr_seat* seat = view->super.wm_server->wm_seat->wlr_seat;
    const char* action = argv[0];
    struct timespec now;
    uint32_t time_msec = now_msec(&now);
    double x, y;
    if(argc < 3 || !parse(argv[1], &x) || !parse(argv[2], &y)) return fail(message, "Expected %s <x> <y> ..", action);

    if(!strcmp(action, "scroll")){
        double steps[] = { [WL_POINTER_AXIS_VERTICAL_SCROLL] = 0., [WL_POINTER_AXIS_HORIZONTAL_SCROLL] = 0. };
        if(argc < 4 || argc > 5 || !parse(argv[3], &steps[WL_POINTER_AXIS_VERTICAL_SCROLL]) ||
                (argc == 5 && !parse(argv[4], &steps[WL_POINTER_AXIS_HORIZONTAL_SCROLL]))) return fail(message, "Expected scroll <x> <y> <steps down> [<steps to the right>]");
        if(!move_pointer(view, x, y, time_msec, message)) return false;
        wlr_seat_pointer_notify_frame(seat); // Else it is about the place before for some programs
        for(int axis=0; axis<2; axis++){
            if(steps[axis] != 0.) wlr_seat_pointer_notify_axis(seat, time_msec, axis, SCROLL_STEP * steps[axis],
                    round(SCROLL_STEP_V120 * steps[axis]), WL_POINTER_AXIS_SOURCE_WHEEL, WL_POINTER_AXIS_RELATIVE_DIRECTION_IDENTICAL);
        }
        wlr_seat_pointer_notify_frame(seat);
        return true;
    }

    uint32_t button = BTN_LEFT;
    double count = 1.;
    bool click = !strcmp(action, "click");
    if(argc > 3 && !parse_button(argv[3], &button)) return fail(message, "Expected left, right or middle instead of '%s'", argv[3]);
    if(argc > 4 && (!click || argc > 5 || !parse(argv[4], &count) || count < 1. || count > MAX_CLICKS || count != trunc(count))){
        return fail(message, "Expected click <x> <y> [left|right|middle] [1..%d]", MAX_CLICKS);
    }
    if(!move_pointer(view, x, y, time_msec, message)) return false;
    wlr_seat_pointer_notify_frame(seat);
    for(int i=0; i<count; i++){
        if(click || !strcmp(action, "press")){
            wlr_seat_pointer_notify_button(seat, time_msec, button, WL_POINTER_BUTTON_STATE_PRESSED);
            wlr_seat_pointer_notify_frame(seat);
        }
        if(click || !strcmp(action, "release")){
            wlr_seat_pointer_notify_button(seat, time_msec, button, WL_POINTER_BUTTON_STATE_RELEASED);
            wlr_seat_pointer_notify_frame(seat);
        }
    }
    return true;
}

/*
 * Keyboard. One of its own, so that what the user holds does not matter. Clients know the keymap of the user already, the
 * American one is for what that lacks
 */
static const struct wlr_keyboard_impl keyboard_impl = { .name = "newm-remote" };

struct remote_keyboard {
    struct wm_server* server;
    struct wlr_seat* seat;
    struct wlr_keyboard base, *previous;
    bool as_person; // I.e. there are key bindings
    struct { uint8_t keycode; bool shift; } latin[256]; // By keysym, which is the character
    uint32_t spare[N_SPARE];
    size_t n_spare;
    uint32_t time_msec;
};

struct held_key {
    xkb_keycode_t keycode;
    bool captured;
};

/* wlr_keyboard_set_keymap writes all of it as text, for clients which have it already */
static bool share_keymap(struct wlr_keyboard* keyboard, const struct wlr_keyboard* with){
    keyboard->xkb_state = xkb_state_new(with->keymap);
    if(!keyboard->xkb_state) return false;
    keyboard->keymap = xkb_keymap_ref(with->keymap);
    memcpy(keyboard->mod_indexes, with->mod_indexes, sizeof(with->mod_indexes));
    memcpy(keyboard->led_indexes, with->led_indexes, sizeof(with->led_indexes));
    return true;
}

static bool set_keymap(struct remote_keyboard* keyboard, struct xkb_keymap* keymap){
    const struct wlr_keyboard* previous = keyboard->previous;
    if(!keymap || !(previous && previous->keymap == keymap ? share_keymap(&keyboard->base, previous) : wlr_keyboard_set_keymap(&keyboard->base, keymap))) return false;
    wlr_seat_set_keyboard(keyboard->seat, &keyboard->base);
    memset(keyboard->latin, 0, sizeof(keyboard->latin));
    xkb_keycode_t last = fmin(UINT8_MAX, xkb_keymap_max_keycode(keymap));
    for(xkb_keycode_t code=xkb_keymap_min_keycode(keymap); code<=last; code++){
        for(xkb_level_index_t level=0; level<2; level++){
            const xkb_keysym_t* keysyms;
            if(xkb_keymap_key_get_syms_by_level(keymap, code, 0, level, &keysyms) != 1 || keysyms[0] >= 256 || keyboard->latin[keysyms[0]].keycode) continue;
            keyboard->latin[keysyms[0]].keycode = code;
            keyboard->latin[keysyms[0]].shift = level == 1;
        }
    }
    return true;
}

static bool set_american(struct remote_keyboard* keyboard, char** message){
    char symbols[N_SPARE * 32] = "";
    size_t at = 0;
    for(size_t i=0; i<keyboard->n_spare; i++){
        at += snprintf(symbols + at, sizeof(symbols) - at, "key <I%u> { [ U%04X ] };", spare_keycodes[i], keyboard->spare[i]);
    }
    char text[sizeof(symbols) + 256];
    snprintf(text, sizeof(text), "xkb_keymap { xkb_keycodes { include \"evdev+aliases(qwerty)\" }; xkb_types { include \"complete\" }; "
            "xkb_compat { include \"complete\" }; xkb_symbols { include \"pc+us+inet(evdev)\" %s }; };", symbols);

    struct xkb_context* context = xkb_context_new(XKB_CONTEXT_NO_FLAGS);
    struct xkb_keymap* keymap = context ? xkb_keymap_new_from_string(context, text, XKB_KEYMAP_FORMAT_TEXT_V1, XKB_KEYMAP_COMPILE_NO_FLAGS) : NULL;
    bool success = set_keymap(keyboard, keymap);
    xkb_keymap_unref(keymap);
    xkb_context_unref(context);
    return success || fail(message, "Could not create a keymap");
}

static bool open_keyboard(struct remote_keyboard* keyboard, struct wm_server* server, char** message){
    struct timespec now;
    keyboard->server = server;
    keyboard->seat = server->wm_seat->wlr_seat;
    keyboard->previous = wlr_seat_get_keyboard(keyboard->seat);
    keyboard->time_msec = now_msec(&now);
    wlr_keyboard_init(&keyboard->base, &keyboard_impl, "newm-remote");
    if(keyboard->previous) wlr_keyboard_set_repeat_info(&keyboard->base, keyboard->previous->repeat_info.rate, keyboard->previous->repeat_info.delay);
    if(set_keymap(keyboard, server->wm_seat->keymap) || set_american(keyboard, message)) return true;
    wlr_keyboard_finish(&keyboard->base);
    return false;
}

static void close_keyboard(struct remote_keyboard* keyboard){
    wlr_seat_set_keyboard(keyboard->seat, keyboard->previous);
    if(keyboard->previous){
        wlr_seat_keyboard_notify_modifiers(keyboard->seat, &keyboard->previous->modifiers);
        if(keyboard->as_person && keyboard->previous->modifiers.depressed) wm_callback_modifiers(&keyboard->previous->modifiers);
    }
    wlr_keyboard_finish(&keyboard->base);
}

static void send_key(struct remote_keyboard* keyboard, struct held_key* key, bool pressed){
    struct wlr_keyboard_key_event event = {
        .time_msec = keyboard->time_msec, .keycode = key->keycode - KEYCODE_OFFSET, .update_state = true,
        .state = pressed ? WL_KEYBOARD_KEY_STATE_PRESSED : WL_KEYBOARD_KEY_STATE_RELEASED
    };
    struct wlr_keyboard_modifiers before = keyboard->base.modifiers;
    wlr_keyboard_notify_key(&keyboard->base, &event);
    bool changed = memcmp(&before, &keyboard->base.modifiers, sizeof(before));

    bool has_bindings = keyboard->as_person && !wm_protocols_shortcuts_inhibited(keyboard->server->wm_protocols, keyboard->seat);
    if(has_bindings){
        char name[WM_KEY_NAME_LENGTH];
        wm_keyboard_get_key_name(&keyboard->base, event.keycode, name);
        bool captured = wm_callback_key(&event, name);
        if(pressed) key->captured = captured;
    }
    if(!key->captured) wlr_seat_keyboard_notify_key(keyboard->seat, event.time_msec, event.keycode, event.state);
    if(changed && !(has_bindings && wm_callback_modifiers(&keyboard->base.modifiers))) wlr_seat_keyboard_notify_modifiers(keyboard->seat, &keyboard->base.modifiers);
}

static bool find_key(const struct remote_keyboard* keyboard, xkb_keysym_t keysym, xkb_keycode_t* keycode, bool* shift){
    if(keysym < 256){
        *keycode = keyboard->latin[keysym].keycode;
        *shift = keyboard->latin[keysym].shift;
        return *keycode;
    }
    struct xkb_keymap* keymap = keyboard->base.keymap;
    xkb_keycode_t last = xkb_keymap_max_keycode(keymap);
    for(xkb_keycode_t code=xkb_keymap_min_keycode(keymap); code<=last; code++){
        for(xkb_level_index_t level=0; level<2; level++){
            const xkb_keysym_t* keysyms;
            if(xkb_keymap_key_get_syms_by_level(keymap, code, 0, level, &keysyms) != 1 || keysyms[0] != keysym) continue;
            *keycode = code;
            *shift = level == 1;
            return true;
        }
    }
    return false;
}

static void press_key(struct remote_keyboard* keyboard, xkb_keycode_t keycode, bool shift){
    struct held_key left_shift = { .keycode = KEY_LEFTSHIFT + KEYCODE_OFFSET }, key = { .keycode = keycode };
    if(shift) send_key(keyboard, &left_shift, true);
    send_key(keyboard, &key, true);
    send_key(keyboard, &key, false);
    if(shift) send_key(keyboard, &left_shift, false);
}

/* 0 at the end, and for invalid UTF-8 */
static uint32_t next_character(const char** at){
    const unsigned char* bytes = (const unsigned char*)*at;
    int length = bytes[0] < 0x80 ? 1 : bytes[0] >= 0xc2 && bytes[0] < 0xe0 ? 2 : bytes[0] >= 0xe0 && bytes[0] < 0xf0 ? 3 : bytes[0] >= 0xf0 && bytes[0] < 0xf5 ? 4 : 0;
    if(!length) return 0;
    uint32_t character = length == 1 ? bytes[0] : bytes[0] & (0x7f >> length);
    for(int i=1; i<length; i++){
        if((bytes[i] & 0xc0) != 0x80) return 0;
        character = character << 6 | (bytes[i] & 0x3f);
    }
    *at += length;
    return character;
}

static xkb_keysym_t to_keysym(uint32_t character){
    return character == '\n' ? XKB_KEY_Return : character == '\t' ? XKB_KEY_Tab : xkb_utf32_to_keysym(character);
}

/* As many of them as fit into a single keymap, returns the rest */
static const char* prepare_characters(struct remote_keyboard* keyboard, const char* text){
    keyboard->n_spare = 0;
    for(const char* at=text; *at;){
        const char* start = at;
        uint32_t character = next_character(&at);
        if(character < 0x80) continue;
        size_t i = 0;
        while(i < keyboard->n_spare && keyboard->spare[i] != character) i++;
        if(i < keyboard->n_spare) continue;
        if(i == N_SPARE) return start;
        keyboard->spare[keyboard->n_spare++] = character;
    }
    return text + strlen(text);
}

static bool type_text(struct wm_server* server, const char* text, char** message){
    struct remote_keyboard keyboard = { 0 };
    if(!open_keyboard(&keyboard, server, message)) return false;
    bool success = true, known = true;
    for(const char* at=text; success && *at;){
        uint32_t character = next_character(&at);
        bool control = character < 0x20 || character == 0x7f;
        if(control && character != '\n' && character != '\t') success = fail(message, "The text has to be UTF-8 without control characters but line breaks and tabs");
        else if(!control) known = known && character < 256 && keyboard.latin[character].keycode;
    }
    while(*text && success){
        const char* end = known ? text + strlen(text) : prepare_characters(&keyboard, text);
        if(!known) success = set_american(&keyboard, message);
        while(success && text < end){
            uint32_t character = next_character(&text);
            xkb_keycode_t keycode = 0;
            bool shift = false;
            for(size_t i=0; i<keyboard.n_spare; i++) if(keyboard.spare[i] == character) keycode = spare_keycodes[i];
            if(!keycode && !find_key(&keyboard, to_keysym(character), &keycode, &shift)) success = fail(message, "There is no key for U+%04X", character);
            else press_key(&keyboard, keycode, shift);
        }
    }
    close_keyboard(&keyboard);
    return success;
}

static xkb_keysym_t parse_keysym(const char* name){
    static const struct { const char* name; xkb_keysym_t keysym; } aliases[] = {
        { "ctrl", XKB_KEY_Control_L }, { "control", XKB_KEY_Control_L }, { "shift", XKB_KEY_Shift_L }, { "alt", XKB_KEY_Alt_L },
        { "super", XKB_KEY_Super_L }, { "meta", XKB_KEY_Super_L }, { "cmd", XKB_KEY_Super_L }, { "win", XKB_KEY_Super_L },
        { "enter", XKB_KEY_Return }, { "esc", XKB_KEY_Escape }, { "del", XKB_KEY_Delete }, { "ins", XKB_KEY_Insert },
        { "pageup", XKB_KEY_Page_Up }, { "pagedown", XKB_KEY_Page_Down }, { "pgup", XKB_KEY_Page_Up }, { "pgdn", XKB_KEY_Page_Down },
        { "arrowleft", XKB_KEY_Left }, { "arrowright", XKB_KEY_Right }, { "arrowup", XKB_KEY_Up }, { "arrowdown", XKB_KEY_Down },
    };
    for(size_t i=0; i<sizeof(aliases) / sizeof(aliases[0]); i++) if(!strcasecmp(aliases[i].name, name)) return aliases[i].keysym;
    const char* end = name;
    uint32_t character = next_character(&end);
    if(character && !*end) return xkb_utf32_to_keysym(character);
    return xkb_keysym_from_name(name, XKB_KEYSYM_CASE_INSENSITIVE);
}

static bool is_modifier(xkb_keysym_t keysym){
    return keysym >= XKB_KEY_Shift_L && keysym <= XKB_KEY_Hyper_R;
}

/* Modifiers in front are those of key bindings, i.e. L-S-h */
static const char* skip_modifier(const char* combination, const char** modifier){
    static const struct { char letter; const char* name; } modifiers[] = { { 'L', "super" }, { 'C', "ctrl" }, { 'A', "alt" }, { 'S', "shift" } };
    for(size_t i=0; i<sizeof(modifiers) / sizeof(modifiers[0]); i++){
        if(combination[0] != modifiers[i].letter || combination[1] != '-') continue;
        *modifier = modifiers[i].name;
        return combination + 2;
    }
    return NULL;
}

static bool find_combination(const struct remote_keyboard* keyboard, const char* combination, struct held_key held[static MAX_HELD], size_t* n, char** message){
    *n = 0;
    bool success = true;
    const char* keys = combination, *next, *modifier;
    char* copy = strdup(combination), *rest, *name;
    if(!copy) return fail(message, "Out of memory");
    while(success && keys){
        if((next = skip_modifier(keys, &modifier))){
            bool shift;
            struct held_key* key = &held[*n];
            if(++*n >= MAX_HELD) success = fail(message, "Too many keys in '%s'", combination);
            else if(!find_key(keyboard, parse_keysym(modifier), &key->keycode, &shift)) success = fail(message, "There is no key %s", modifier);
            key->captured = false;
            keys = *next ? next : NULL;
        }else break;
    }
    rest = keys ? copy + (keys - combination) : NULL;
    while(success && (name = strsep(&rest, "+"))){
        /* The key + itself, alone or as in ctrl++ */
        if(!*name && rest && !*rest){
            name = "plus";
            rest = NULL;
        }
        bool shift;
        xkb_keycode_t keycode;
        xkb_keysym_t keysym = *name ? parse_keysym(name) : XKB_KEY_NoSymbol;
        if(keysym == XKB_KEY_NoSymbol || !find_key(keyboard, keysym, &keycode, &shift)) success = fail(message, "Unknown key '%s' in '%s'", name, combination);
        else if(*n + (shift ? 2 : 1) > MAX_HELD) success = fail(message, "Too many keys in '%s'", combination);
        else{
            if(shift) held[(*n)++] = (struct held_key){ .keycode = KEY_LEFTSHIFT + KEYCODE_OFFSET };
            held[(*n)++] = (struct held_key){ .keycode = keycode };
        }
    }
    free(copy);
    return success;
}

/* e.g. ctrl+shift+t, or C-S-t as in key bindings */
static bool hold_combination(struct remote_keyboard* keyboard, const char* combination, struct held_key held[static MAX_HELD], size_t* n, char** message){
    if(!find_combination(keyboard, combination, held, n, message)){
        free(*message);
        *message = NULL;
        if(!set_american(keyboard, message) || !find_combination(keyboard, combination, held, n, message)) return false;
    }
    for(size_t i=0; i<*n; i++) send_key(keyboard, &held[i], true);
    return true;
}

static void release_keys(struct remote_keyboard* keyboard, struct held_key* held, size_t n){
    while(n > 0) send_key(keyboard, &held[--n], false);
}

/* So that it is noticed if something else than expected gets the keys */
static bool tell_focus(struct wm_server* server, char** message){
    struct wlr_surface* surface = server->wm_seat->wlr_seat->keyboard_state.focused_surface;
    struct wm_view* view = surface ? wm_server_view_for_surface(server, surface) : NULL;
    if(!view) return asprintf(message, "Nothing has the keyboard") >= 0;
    const char *title, *app_id, *role;
    wm_view_get_info(view, &title, &app_id, &role);
    if(!app_id) app_id = "unnamed";
    if(view->vtable != &wm_view_layer_vtable) return asprintf(message, "The keyboard is at window %" PRIu64 ", %s: %s", view->id, app_id, title ? title : "") >= 0;
    return asprintf(message, "The keyboard is at layer %" PRIu64 ", %s%s", view->id, app_id,
        wm_view_layer_holds_keyboard(view) ? ", which keeps it until it is closed, e.g. by the key Escape" : "") >= 0;
}

static bool press_keys(struct wm_server* server, bool as_person, size_t argc, const char** argv, char** message){
    struct remote_keyboard keyboard = { .as_person = as_person };
    for(size_t i=0; i + 1<argc; i++){
        if(is_modifier(parse_keysym(argv[i]))) return fail(message, "Nothing has been pressed. Keys to be pressed together are a single one: %s+%s", argv[i], argv[i + 1]);
    }
    if(!open_keyboard(&keyboard, server, message)) return false;
    bool success = true, captured = false, super = false;
    for(size_t i=0; success && i<argc; i++){
        /* Key bindings of several steps: "L-y r" */
        char* copy = strdup(argv[i]), *rest = copy, *combination;
        while(success && (combination = strsep(&rest, " "))){
            struct held_key held[MAX_HELD];
            size_t n;
            if(!*combination) continue;
            /* Possibly by the previous one */
            success = is_locked(server) ? fail(message, "The session is locked") : hold_combination(&keyboard, combination, held, &n, message);
            if(!success) break;
            captured = held[n - 1].captured;
            for(size_t j=0; j<n; j++) super |= held[j].keycode == KEY_LEFTMETA + KEYCODE_OFFSET || held[j].keycode == KEY_RIGHTMETA + KEYCODE_OFFSET;
            release_keys(&keyboard, held, n);
        }
        free(copy);
    }
    close_keyboard(&keyboard);
    if(success && captured) return asprintf(message, "This is a key binding of newm") >= 0;
    if(success && super && !as_person) return asprintf(message, "Only the window got it, for key bindings of newm press it without window") >= 0;
    return success;
}

/* click <x> <y> <button> <count> <keys held meanwhile> */
static bool click_with_keys(struct wm_view* view, const char** argv, char** message){
    struct remote_keyboard keyboard = { 0 };
    struct held_key held[MAX_HELD];
    size_t n;
    if(!open_keyboard(&keyboard, view->super.wm_server, message)) return false;
    bool success = hold_combination(&keyboard, argv[5], held, &n, message);
    if(success){
        success = use_pointer(view, 5, argv, message);
        release_keys(&keyboard, held, n);
    }
    close_keyboard(&keyboard);
    return success;
}

bool wm_remote_has_action(const char* action){
    const char* at = WM_REMOTE_ACTIONS;
    size_t length = strlen(action);
    for(; at; at = strchr(at, '|')){
        at += *at == '|';
        if(length && !strncmp(at, action, length) && (at[length] == '|' || !at[length])) return true;
    }
    return false;
}

static bool focus(struct wm_view* view){
    struct wm_seat* seat = view->super.wm_server->wm_seat;
    if(!wm_view_is_focused(view)) wm_callback_view_event(view, "request_activate");
    if(!wm_view_is_focused(view) && !wm_view_layer_refuses_keyboard(view)) wm_view_focus(view, seat);
    return wm_view_is_focused(view);
}

static bool use_keyboard(struct wm_server* server, bool as_person, size_t argc, const char** argv, char** message){
    if(argc < 2 || (!strcmp(argv[0], "type") && argc > 2)) return fail(message, "Expected type <text>|key <key>[+<key> ..] ..");
    return !strcmp(argv[0], "type") ? type_text(server, argv[1], message) : press_keys(server, as_person, argc - 1, argv + 1, message);
}

bool wm_remote_run(struct wm_view* view, size_t argc, const char** argv, char** message){
    struct wm_server* server = view->super.wm_server;
    if(is_locked(server)) return fail(message, "The session is locked");
    if(!strcmp(argv[0], "size")){
        int width, height;
        wm_view_get_size(view, &width, &height);
        return tell_size(width, height, message);
    }
    wm_view_wake(view);
    if(!strcmp(argv[0], "rest")) return tell_rest(view, message);
    if(!strcmp(argv[0], "capture")) return capture_view(view, argc - 1, argv + 1, message);

    wm_seat_notify_activity(server->wm_seat);
    bool keyboard = !strcmp(argv[0], "type") || !strcmp(argv[0], "key");
    /* Bars are clicked without */
    bool focuses = keyboard || (strcmp(argv[0], "hover") && strcmp(argv[0], "scroll") && strcmp(argv[0], "release") && !wm_view_layer_refuses_keyboard(view));
    if(focuses && !focus(view)){
        char* holder = NULL;
        if(tell_focus(server, &holder)) fail(message, "The window does not take the focus. %s", holder);
        free(holder);
        return false;
    }
    if(keyboard) return use_keyboard(server, false, argc, argv, message);
    return argc == 6 && !strcmp(argv[0], "click") ? click_with_keys(view, argv, message) : use_pointer(view, argc, argv, message);
}

bool wm_remote_run_keyboard(struct wm_server* server, size_t argc, const char** argv, char** message){
    if(is_locked(server)) return fail(message, "The session is locked");
    if(argc == 1 && !strcmp(argv[0], "focus")) return tell_focus(server, message);
    if(argc < 1 || (strcmp(argv[0], "type") && strcmp(argv[0], "key"))) return fail(message, "Expected keyboard focus|type <text>|key <key>[+<key> ..] ..");
    if(!strcmp(argv[0], "type") && !server->wm_seat->wlr_seat->keyboard_state.focused_surface) return fail(message, "Nothing has the keyboard. Click on something first, or tell the window");
    wm_seat_notify_activity(server->wm_seat);
    return use_keyboard(server, true, argc, argv, message);
}

bool wm_remote_run_at_output(struct wm_output* output, size_t argc, const char** argv, char** message){
    struct wm_server* server = output->wm_server;
    struct wlr_seat* seat = server->wm_seat->wlr_seat;
    double x, y;
    int width, height;
    wlr_output_transformed_resolution(output->wlr_output, &width, &height);
    if(!strcmp(argv[0], "size")) return tell_size(width, height, message);
    if(!strcmp(argv[0], "rest")) return describe_rest(server->constant_damage_mode || is_animated(server) ? wm_now_msec() : server->changed_msec, message);
    if(is_locked(server)) return fail(message, "The session is locked");
    if(argc < 3 || argc > 6 || !parse(argv[1], &x) || !parse(argv[2], &y)) return fail(message, "Expected %s <x> <y> ..", argv[0]);
    if(x < 0. || y < 0. || x >= width || y >= height) return fail(message, "%s is only %dx%d", output->wlr_output->name, width, height);

    struct wlr_box box;
    wlr_output_layout_get_box(server->wm_layout->wlr_output_layout, output->wlr_output, &box);
    x = box.x + x * box.width / width;
    y = box.y + y * box.height / height;

    double view_x, view_y;
    struct wlr_surface* surface;
    struct wm_view* view = NULL;
    /* As long as a button is pressed it is about the window where that was, unless something is dragged */
    if(seat->pointer_state.button_count > 0 && !seat->drag) view = wm_server_view_for_surface(server, seat->pointer_state.focused_surface);
    if(view){
        double display_x, display_y, display_width, display_height;
        int view_width, view_height;
        wm_content_get_box(&view->super, &display_x, &display_y, &display_width, &display_height);
        wm_view_get_size(view, &view_width, &view_height);
        view_x = (x - display_x) * view_width / display_width;
        view_y = (y - display_y) * view_height / display_height;
    }else view = wm_server_view_at(server, x, y, &view_x, &view_y, &surface, NULL, NULL, NULL, NULL);

    if(!view){
        if(seat->pointer_state.button_count == 0) return fail(message, "There is no window");
        struct timespec now;
        wlr_seat_pointer_notify_clear_focus(seat);
        if(!strcmp(argv[0], "release")) wlr_seat_pointer_notify_button(seat, now_msec(&now), BTN_LEFT, WL_POINTER_BUTTON_STATE_RELEASED);
        return true;
    }

    int offset_x, offset_y;
    wm_view_get_offset(view, &offset_x, &offset_y);
    char at_x[32], at_y[32];
    snprintf(at_x, sizeof(at_x), "%.2f", view_x - offset_x);
    snprintf(at_y, sizeof(at_y), "%.2f", view_y - offset_y);
    const char* words[6] = { argv[0], at_x, at_y };
    for(size_t i=3; i<argc; i++) words[i] = argv[i];
    uint64_t id = view->id;
    return wm_remote_run(view, argc, words, message) && asprintf(message, "%" PRIu64, id) >= 0;
}

bool wm_remote_read_clipboard(struct wm_server* server, size_t argc, const char** argv, char** message){
    static const char* const types[] = { "text/plain;charset=utf-8", "UTF8_STRING", "text/plain" };
    struct wlr_data_source* source = server->wm_seat->wlr_seat->selection_source;
    if(argc != 1) return fail(message, "Expected clipboard <file>|rest");
    if(is_locked(server)) return fail(message, "The session is locked");
    if(!strcmp(argv[0], "rest")) return describe_rest(server->wm_seat->copied_msec, message);
    for(size_t i=0; source && i<sizeof(types) / sizeof(types[0]); i++){
        char** offered;
        wl_array_for_each(offered, &source->mime_types){
            if(strcmp(*offered, types[i])) continue;
            int fd = open(argv[0], O_WRONLY | O_NONBLOCK | O_CLOEXEC);
            if(fd < 0) return fail(message, "Could not open %s: %s", argv[0], strerror(errno));
            fcntl(fd, F_SETFL, 0);
            wlr_data_source_send(source, types[i], fd);
            return true;
        }
    }
    return fail(message, source ? "What has been copied is not text" : "Nothing has been copied");
}
