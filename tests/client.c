/*
 * client window <title> <rrggbb>    A window in a single color, until it is closed
 * client input <title>              A black one, printing the input it gets
 * client capture <title>            Prints the color in the middle of the window, captured by ext-image-copy-capture
 * client capture-output             The same at 10, 10 of the first output
 * client wallpaper <rrggbb>          Covers the background layer until SIGTERM
 * client launcher                    A layer surface of a single pixel, taking the keyboard on SIGUSR1 and returning it with the next one
 * client tiny                        A layer surface of a single pixel, until it is told to draw the next frame
 * client lock <rrggbb>              Locks the session until SIGTERM, then unlocks
 */
#define _GNU_SOURCE

#include <poll.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/signalfd.h>
#include <unistd.h>
#include <wayland-client.h>
#include <xkbcommon/xkbcommon.h>

#include "ext-foreign-toplevel-list-v1-client-protocol.h"
#include "ext-image-capture-source-v1-client-protocol.h"
#include "ext-image-copy-capture-v1-client-protocol.h"
#include "ext-session-lock-v1-client-protocol.h"
#include "wlr-layer-shell-unstable-v1-client-protocol.h"
#include "xdg-shell-client-protocol.h"

static struct wl_display* display;
static struct wl_compositor* compositor;
static struct wl_shm* shm;
static struct wl_seat* seat;
static struct wl_output* output;
static struct xdg_wm_base* wm_base;
static struct ext_foreign_toplevel_list_v1* toplevel_list;
static struct ext_output_image_capture_source_manager_v1* output_sources;
static struct ext_foreign_toplevel_image_capture_source_manager_v1* toplevel_sources;
static struct ext_image_copy_capture_manager_v1* capture_manager;
static struct ext_session_lock_manager_v1* lock_manager;
static struct zwlr_layer_shell_v1* layer_shell;

static const char* title;
static uint32_t color;
static struct wl_surface* surface;
static uint32_t* pixels;
static bool closed;

static void noop(){}

static volatile sig_atomic_t signalled;
static void handle_signal(int signal){ signalled = 1; }

static void die(const char* message){
    fprintf(stderr, "client: %s\n", message);
    exit(EXIT_FAILURE);
}

static struct wl_buffer* create_buffer(uint32_t width, uint32_t height, uint32_t fill){
    size_t size = (size_t)width * height * 4;
    int fd = memfd_create("client", MFD_CLOEXEC);
    if(fd < 0 || ftruncate(fd, size)) die("No memory");
    pixels = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if(pixels == MAP_FAILED) die("No memory");
    for(size_t i=0; i<(size_t)width * height; i++) pixels[i] = fill;
    struct wl_shm_pool* pool = wl_shm_create_pool(shm, fd, size);
    struct wl_buffer* buffer = wl_shm_pool_create_buffer(pool, 0, width, height, width * 4, WL_SHM_FORMAT_XRGB8888);
    wl_shm_pool_destroy(pool);
    close(fd);
    return buffer;
}

static void show_on(struct wl_surface* target, uint32_t fill, uint32_t width, uint32_t height){
    wl_surface_attach(target, create_buffer(width, height, fill), 0, 0);
    wl_surface_damage_buffer(target, 0, 0, width, height);
    wl_surface_commit(target);
}
static void show(uint32_t width, uint32_t height){ show_on(surface, color, width, height); }

static void global(void* data, struct wl_registry* registry, uint32_t name, const char* interface, uint32_t version){
    const struct { const struct wl_interface* interface; void** target; } globals[] = {
        { &wl_compositor_interface, (void**)&compositor },
        { &wl_shm_interface, (void**)&shm },
        { &wl_seat_interface, (void**)&seat },
        { &wl_output_interface, (void**)&output },
        { &xdg_wm_base_interface, (void**)&wm_base },
        { &ext_foreign_toplevel_list_v1_interface, (void**)&toplevel_list },
        { &ext_output_image_capture_source_manager_v1_interface, (void**)&output_sources },
        { &ext_foreign_toplevel_image_capture_source_manager_v1_interface, (void**)&toplevel_sources },
        { &ext_image_copy_capture_manager_v1_interface, (void**)&capture_manager },
        { &ext_session_lock_manager_v1_interface, (void**)&lock_manager },
        { &zwlr_layer_shell_v1_interface, (void**)&layer_shell },
    };
    for(size_t i=0; i<sizeof(globals) / sizeof(globals[0]); i++){
        uint32_t max_version = globals[i].target == (void**)&compositor ? 6 : 4;
        if(!strcmp(globals[i].interface->name, interface) && !*globals[i].target) *globals[i].target = wl_registry_bind(registry, name, globals[i].interface, version < max_version ? version : max_version);
    }
}
static const struct wl_registry_listener registry_listener = { .global = global, .global_remove = noop };

/* Window */
static int32_t toplevel_width, toplevel_height;
static bool toplevel_tiled;
static void toplevel_configure(void* data, struct xdg_toplevel* toplevel, int32_t width, int32_t height, struct wl_array* states){
    toplevel_width = width;
    toplevel_height = height;
    toplevel_tiled = false;
    uint32_t* state;
    wl_array_for_each(state, states) toplevel_tiled |= *state == XDG_TOPLEVEL_STATE_TILED_LEFT;
}
static void toplevel_close(void* data, struct xdg_toplevel* toplevel){ closed = true; }
static const struct xdg_toplevel_listener toplevel_listener = { .configure = toplevel_configure, .close = toplevel_close, .configure_bounds = noop, .wm_capabilities = noop };

/* Without it, a size is of no use to clients which draw in pixels, e.g. mpv */
static int32_t preferred_scale;
static void surface_preferred_scale(void* data, struct wl_surface* scaled, int32_t scale){ preferred_scale = scale; }
static const struct wl_surface_listener scale_listener = { .enter = noop, .leave = noop, .preferred_buffer_scale = surface_preferred_scale, .preferred_buffer_transform = noop };

static void surface_configure(void* data, struct xdg_surface* xdg_surface, uint32_t serial){
    if(toplevel_width > 0 && !preferred_scale) die("Got a size before the scale");
    xdg_surface_ack_configure(xdg_surface, serial);
    show(toplevel_width > 0 ? toplevel_width : 100, toplevel_height > 0 ? toplevel_height : 100);
}
static const struct xdg_surface_listener surface_listener = { .configure = surface_configure };

static void ping(void* data, struct xdg_wm_base* base, uint32_t serial){ xdg_wm_base_pong(base, serial); }
static const struct xdg_wm_base_listener wm_base_listener = { .ping = ping };

static struct xdg_surface* open_toplevel(void){
    xdg_wm_base_add_listener(wm_base, &wm_base_listener, NULL);
    surface = wl_compositor_create_surface(compositor);
    wl_surface_add_listener(surface, &scale_listener, NULL);
    struct xdg_surface* xdg_surface = xdg_wm_base_get_xdg_surface(wm_base, surface);
    xdg_surface_add_listener(xdg_surface, &surface_listener, NULL);
    struct xdg_toplevel* toplevel = xdg_surface_get_toplevel(xdg_surface);
    xdg_toplevel_add_listener(toplevel, &toplevel_listener, NULL);
    xdg_toplevel_set_title(toplevel, title);
    xdg_toplevel_set_app_id(toplevel, "newm-test");
    wl_surface_commit(surface);
    return xdg_surface;
}

static void run_window(void){
    open_toplevel();
    while(!closed && wl_display_dispatch(display) >= 0);
}

/* A window with a popup in its corner, which moves away once signalled */
static struct wl_surface* popup_surface;
static bool popup_shown, popup_moved;
static void popup_repositioned(void* data, struct xdg_popup* popup, uint32_t token){ popup_moved = true; }
static const struct xdg_popup_listener popup_listener = { .configure = noop, .popup_done = noop, .repositioned = popup_repositioned };
static void popup_configure(void* data, struct xdg_surface* xdg_surface, uint32_t serial){
    xdg_surface_ack_configure(xdg_surface, serial);
    if(popup_shown) wl_surface_commit(popup_surface);
    else show_on(popup_surface, 0x0000ff, 100, 100);
    popup_shown = true;
}
static const struct xdg_surface_listener popup_surface_listener = { .configure = popup_configure };

static struct xdg_positioner* place_popup(int32_t x, int32_t y){
    struct xdg_positioner* positioner = xdg_wm_base_create_positioner(wm_base);
    xdg_positioner_set_size(positioner, 100, 100);
    xdg_positioner_set_anchor_rect(positioner, x, y, 1, 1);
    xdg_positioner_set_gravity(positioner, XDG_POSITIONER_GRAVITY_BOTTOM_RIGHT);
    return positioner;
}

static void run_popup(void){
    sigaction(SIGUSR1, &(struct sigaction){ .sa_handler = handle_signal }, NULL);
    struct xdg_surface* parent = open_toplevel();
    while(!pixels && wl_display_dispatch(display) >= 0);
    if(!toplevel_tiled) die("Not known to be tiled from the beginning");

    popup_surface = wl_compositor_create_surface(compositor);
    struct xdg_surface* xdg_surface = xdg_wm_base_get_xdg_surface(wm_base, popup_surface);
    xdg_surface_add_listener(xdg_surface, &popup_surface_listener, NULL);
    struct xdg_popup* popup = xdg_surface_get_popup(xdg_surface, parent, place_popup(0, 0));
    xdg_popup_add_listener(popup, &popup_listener, NULL);
    wl_surface_commit(popup_surface);
    while(!popup_shown && wl_display_dispatch(display) >= 0);

    while(!signalled && wl_display_roundtrip(display) >= 0) usleep(10000);
    xdg_popup_reposition(popup, place_popup(200, 200), 1);
    while(!popup_moved && wl_display_dispatch(display) >= 0);
    while(!closed && wl_display_dispatch(display) >= 0);
}

/* A window which prints what it receives */
static struct xkb_context* xkb;
static struct xkb_state* keys;
static void pointer_motion(void* data, struct wl_pointer* pointer, uint32_t time, wl_fixed_t x, wl_fixed_t y){ printf("at %g %g\n", wl_fixed_to_double(x), wl_fixed_to_double(y)); }
static void pointer_enter(void* data, struct wl_pointer* pointer, uint32_t serial, struct wl_surface* entered, wl_fixed_t x, wl_fixed_t y){ pointer_motion(data, pointer, 0, x, y); }
static void pointer_button(void* data, struct wl_pointer* pointer, uint32_t serial, uint32_t time, uint32_t button, uint32_t state){ printf("button %x %u\n", button, state); }
static void pointer_axis(void* data, struct wl_pointer* pointer, uint32_t time, uint32_t axis, wl_fixed_t value){ printf("axis %u %g\n", axis, wl_fixed_to_double(value)); }
static const struct wl_pointer_listener pointer_listener = { .enter = pointer_enter, .leave = noop, .motion = pointer_motion, .button = pointer_button, .axis = pointer_axis,
    .frame = noop, .axis_source = noop, .axis_stop = noop, .axis_discrete = noop };
static void keyboard_keymap(void* data, struct wl_keyboard* keyboard, uint32_t format, int32_t fd, uint32_t size){
    char* text = mmap(NULL, size, PROT_READ, MAP_PRIVATE, fd, 0);
    struct xkb_keymap* keymap = xkb_keymap_new_from_string(xkb, text, XKB_KEYMAP_FORMAT_TEXT_V1, XKB_KEYMAP_COMPILE_NO_FLAGS);
    munmap(text, size);
    close(fd);
    xkb_state_unref(keys);
    keys = xkb_state_new(keymap);
    xkb_keymap_unref(keymap);
}
static void keyboard_key(void* data, struct wl_keyboard* keyboard, uint32_t serial, uint32_t time, uint32_t key, uint32_t state){
    char name[64];
    if(!state) return;
    xkb_keysym_get_name(xkb_state_key_get_one_sym(keys, key + 8), name, sizeof(name));
    printf("key %s%s\n", xkb_state_mod_name_is_active(keys, XKB_MOD_NAME_CTRL, XKB_STATE_MODS_EFFECTIVE) > 0 ? "ctrl+" : "", name);
}
static void keyboard_modifiers(void* data, struct wl_keyboard* keyboard, uint32_t serial, uint32_t depressed, uint32_t latched, uint32_t locked, uint32_t group){
    if(keys) xkb_state_update_mask(keys, depressed, latched, locked, 0, 0, group);
}
static const struct wl_keyboard_listener keyboard_listener = { .keymap = keyboard_keymap, .enter = noop, .leave = noop, .key = keyboard_key, .modifiers = keyboard_modifiers, .repeat_info = noop };

static void run_input(void){
    setlinebuf(stdout);
    xkb = xkb_context_new(XKB_CONTEXT_NO_FLAGS);
    wl_pointer_add_listener(wl_seat_get_pointer(seat), &pointer_listener, NULL);
    wl_keyboard_add_listener(wl_seat_get_keyboard(seat), &keyboard_listener, NULL);
    run_window();
}

/* Layers */
static void layer_configure(void* data, struct zwlr_layer_surface_v1* layer_surface, uint32_t serial, uint32_t width, uint32_t height){
    zwlr_layer_surface_v1_ack_configure(layer_surface, serial);
    show(width, height);
}
static const struct zwlr_layer_surface_v1_listener layer_listener = { .configure = layer_configure, .closed = noop };

static struct zwlr_layer_surface_v1* create_layer(void){
    surface = wl_compositor_create_surface(compositor);
    struct zwlr_layer_surface_v1* layer_surface = zwlr_layer_shell_v1_get_layer_surface(layer_shell, surface, NULL, ZWLR_LAYER_SHELL_V1_LAYER_BACKGROUND, "newm-test");
    zwlr_layer_surface_v1_add_listener(layer_surface, &layer_listener, NULL);
    zwlr_layer_surface_v1_set_exclusive_zone(layer_surface, -1);
    return layer_surface;
}

static void run_wallpaper(void){
    zwlr_layer_surface_v1_set_anchor(create_layer(), ZWLR_LAYER_SURFACE_V1_ANCHOR_TOP | ZWLR_LAYER_SURFACE_V1_ANCHOR_BOTTOM |
            ZWLR_LAYER_SURFACE_V1_ANCHOR_LEFT | ZWLR_LAYER_SURFACE_V1_ANCHOR_RIGHT);
    wl_surface_commit(surface);
    while(wl_display_dispatch(display) >= 0);
}

static void launcher_enter(void* data, struct wl_keyboard* keyboard, uint32_t serial, struct wl_surface* entered, struct wl_array* pressed){ puts("enter"); }
static void launcher_leave(void* data, struct wl_keyboard* keyboard, uint32_t serial, struct wl_surface* left){ puts("leave"); }
static const struct wl_keyboard_listener launcher_listener = { .keymap = noop, .enter = launcher_enter, .leave = launcher_leave, .key = noop, .modifiers = noop, .repeat_info = noop };

static void run_launcher(void){
    setlinebuf(stdout);
    wl_keyboard_add_listener(wl_seat_get_keyboard(seat), &launcher_listener, NULL);
    struct zwlr_layer_surface_v1* layer_surface = create_layer();
    zwlr_layer_surface_v1_set_size(layer_surface, 1, 1);
    wl_surface_commit(surface);
    sigset_t toggle;
    sigemptyset(&toggle);
    sigaddset(&toggle, SIGUSR1);
    sigprocmask(SIG_BLOCK, &toggle, NULL);
    struct pollfd fds[] = { { .fd = wl_display_get_fd(display), .events = POLLIN }, { .fd = signalfd(-1, &toggle, SFD_CLOEXEC), .events = POLLIN } };
    for(bool shown = false;;){
        wl_display_flush(display);
        if(poll(fds, 2, -1) < 0 || (fds[0].revents && wl_display_dispatch(display) < 0)) return;
        if(!fds[1].revents) continue;
        struct signalfd_siginfo info;
        if(read(fds[1].fd, &info, sizeof(info)) != sizeof(info)) die("No signal");
        shown = !shown;
        zwlr_layer_surface_v1_set_layer(layer_surface, shown ? ZWLR_LAYER_SHELL_V1_LAYER_OVERLAY : ZWLR_LAYER_SHELL_V1_LAYER_BACKGROUND);
        zwlr_layer_surface_v1_set_keyboard_interactivity(layer_surface, shown);
        wl_surface_commit(surface);
    }
}

static bool drawn;
static void frame_done(void* data, struct wl_callback* callback, uint32_t time){ drawn = true; }
static const struct wl_callback_listener frame_done_listener = { .done = frame_done };

static void run_tiny(void){
    zwlr_layer_surface_v1_set_size(create_layer(), 1, 1);
    wl_surface_commit(surface);
    while(!pixels && wl_display_dispatch(display) >= 0);
    wl_callback_add_listener(wl_surface_frame(surface), &frame_done_listener, NULL);
    wl_surface_commit(surface);
    while(!drawn && wl_display_dispatch(display) >= 0);
}

/* Capture */
static struct ext_foreign_toplevel_handle_v1* found;
static void handle_title(void* data, struct ext_foreign_toplevel_handle_v1* handle, const char* name){ if(!strcmp(name, title)) found = handle; }
static const struct ext_foreign_toplevel_handle_v1_listener handle_listener = { .closed = noop, .done = noop, .title = handle_title, .app_id = noop, .identifier = noop };
static void list_toplevel(void* data, struct ext_foreign_toplevel_list_v1* list, struct ext_foreign_toplevel_handle_v1* handle){
    ext_foreign_toplevel_handle_v1_add_listener(handle, &handle_listener, NULL);
}
static const struct ext_foreign_toplevel_list_v1_listener list_listener = { .toplevel = list_toplevel, .finished = noop };

static uint32_t capture_width, capture_height;
static bool constraints_done, captured;
static void buffer_size(void* data, struct ext_image_copy_capture_session_v1* session, uint32_t width, uint32_t height){ capture_width = width; capture_height = height; }
static void session_done(void* data, struct ext_image_copy_capture_session_v1* session){ constraints_done = true; }
static void session_stopped(void* data, struct ext_image_copy_capture_session_v1* session){ die("Capture session stopped"); }
static const struct ext_image_copy_capture_session_v1_listener session_listener = { .buffer_size = buffer_size, .shm_format = noop, .dmabuf_device = noop, .dmabuf_format = noop, .done = session_done, .stopped = session_stopped };
static void frame_ready(void* data, struct ext_image_copy_capture_frame_v1* frame){ captured = true; }
static void frame_failed(void* data, struct ext_image_copy_capture_frame_v1* frame, uint32_t reason){ die("Capture failed"); }
static const struct ext_image_copy_capture_frame_v1_listener frame_listener = { .transform = noop, .damage = noop, .presentation_time = noop, .ready = frame_ready, .failed = frame_failed };

static void capture(struct ext_image_capture_source_v1* source, bool middle){
    struct ext_image_copy_capture_session_v1* session = ext_image_copy_capture_manager_v1_create_session(capture_manager, source, 0);
    ext_image_copy_capture_session_v1_add_listener(session, &session_listener, NULL);
    while(!constraints_done && wl_display_dispatch(display) >= 0);
    if(capture_width == 0 || capture_height == 0) die("Nothing to capture");

    struct ext_image_copy_capture_frame_v1* frame = ext_image_copy_capture_session_v1_create_frame(session);
    ext_image_copy_capture_frame_v1_add_listener(frame, &frame_listener, NULL);
    ext_image_copy_capture_frame_v1_attach_buffer(frame, create_buffer(capture_width, capture_height, 0));
    ext_image_copy_capture_frame_v1_damage_buffer(frame, 0, 0, capture_width, capture_height);
    ext_image_copy_capture_frame_v1_capture(frame);
    while(!captured && wl_display_dispatch(display) >= 0);

    size_t at = middle ? capture_height / 2 * capture_width + capture_width / 2 : 10 * capture_width + 10;
    printf("%ux%u %06x\n", capture_width, capture_height, pixels[at] & 0xffffff);
}

/* Lock */
static bool locked;
static void on_locked(void* data, struct ext_session_lock_v1* lock){ locked = true; }
static void on_finished(void* data, struct ext_session_lock_v1* lock){ die("Lock refused"); }
static const struct ext_session_lock_v1_listener lock_listener = { .locked = on_locked, .finished = on_finished };
static void lock_configure(void* data, struct ext_session_lock_surface_v1* lock_surface, uint32_t serial, uint32_t width, uint32_t height){
    ext_session_lock_surface_v1_ack_configure(lock_surface, serial);
    show(width, height);
}
static const struct ext_session_lock_surface_v1_listener lock_surface_listener = { .configure = lock_configure };

static void run_lock(void){
    sigaction(SIGTERM, &(struct sigaction){ .sa_handler = handle_signal }, NULL);
    struct ext_session_lock_v1* lock = ext_session_lock_manager_v1_lock(lock_manager);
    ext_session_lock_v1_add_listener(lock, &lock_listener, NULL);
    surface = wl_compositor_create_surface(compositor);
    struct ext_session_lock_surface_v1* lock_surface = ext_session_lock_v1_get_lock_surface(lock, surface, output);
    ext_session_lock_surface_v1_add_listener(lock_surface, &lock_surface_listener, NULL);
    wl_display_roundtrip(display);
    wl_display_roundtrip(display);
    if(!locked) die("Not locked");
    while(!signalled) pause();
    ext_session_lock_v1_unlock_and_destroy(lock);
    wl_display_roundtrip(display);
}

int main(int argc, char** argv){
    if(argc < 2) die("Expected window, capture, capture-output or lock");
    display = wl_display_connect(NULL);
    if(!display) die("No compositor");
    struct wl_registry* registry = wl_display_get_registry(display);
    wl_registry_add_listener(registry, &registry_listener, NULL);
    wl_display_roundtrip(display);

    if(!strcmp(argv[1], "window") && argc == 4){
        title = argv[2];
        color = strtoul(argv[3], NULL, 16);
        run_window();
    }else if(!strcmp(argv[1], "popup") && argc == 4){
        title = argv[2];
        color = strtoul(argv[3], NULL, 16);
        run_popup();
    }else if(!strcmp(argv[1], "input") && argc == 3){
        title = argv[2];
        run_input();
    }else if(!strcmp(argv[1], "capture") && argc == 3){
        title = argv[2];
        ext_foreign_toplevel_list_v1_add_listener(toplevel_list, &list_listener, NULL);
        wl_display_roundtrip(display);
        wl_display_roundtrip(display);
        if(!found) die("No such window");
        capture(ext_foreign_toplevel_image_capture_source_manager_v1_create_source(toplevel_sources, found), true);
    }else if(!strcmp(argv[1], "wallpaper") && argc == 3){
        color = strtoul(argv[2], NULL, 16);
        run_wallpaper();
    }else if(!strcmp(argv[1], "launcher")){
        run_launcher();
    }else if(!strcmp(argv[1], "tiny")){
        run_tiny();
    }else if(!strcmp(argv[1], "capture-output")){
        capture(ext_output_image_capture_source_manager_v1_create_source(output_sources, output), false);
    }else if(!strcmp(argv[1], "lock") && argc == 3){
        color = strtoul(argv[2], NULL, 16);
        run_lock();
    }else{
        die("Invalid arguments");
    }
    return EXIT_SUCCESS;
}
