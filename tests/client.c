/*
 * client window <title> <rrggbb>    A window in a single color, until it is closed
 * client fullscreen <title>         A gray one which wants to be fullscreen from the beginning
 * client pattern <title>            Every pixel in another color than the ones next to it, for the exact scale. Pixel x, y is
 *                                   ((73 x) & 255) << 16 | ((151 y) & 255) << 8 | ((x ^ y ^ (x >> 8) * 29 ^ (y >> 8) * 53) & 255)
 * client frames <title>             A gray one which prints a line for every frame it may draw, and if it is suspended or resumed
 * client input <title>              A black one, printing the input it gets
 * client drag <title>                A black one. Pressing a button drags a white icon of 40x20, with twice the pixels, 10 to the left and 5 above the pointer.
 *                                   Prints the scale the icon is asked for
 * client compose <title>             A black one with a text field, and a popup of an input method at it: 200x100 of the pattern
 * client capture <title>            Prints the color in the middle of the window, captured by ext-image-copy-capture
 * client capture-output [<file>]    The same at 10, 10 of the first output. All of it is written to the file, xrgb8888
 * client wallpaper <rrggbb>          Covers the background layer until SIGTERM
 * client launcher                    A layer surface of a single pixel, taking the keyboard on SIGUSR1 and returning it with the next one
 * client glass                       Covers everything, invisibly, and wants a rounded box behind it to be blurred. With each SIGUSR1:
 *                                   no region, the box again, no effect at all. Prints the capabilities
 * client tiny                        A layer surface of a single pixel, until it is told to draw the next frame
 * client press <key>..                Presses and releases them one after the other, by keysym. With modifiers: L-a
 * client lock <rrggbb>              Locks the session until SIGTERM, then unlocks
 * client lock-pattern                The same with the pattern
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

#include "ext-background-effect-v1-client-protocol.h"
#include "ext-foreign-toplevel-list-v1-client-protocol.h"
#include "ext-image-capture-source-v1-client-protocol.h"
#include "ext-image-copy-capture-v1-client-protocol.h"
#include "ext-session-lock-v1-client-protocol.h"
#include "fractional-scale-v1-client-protocol.h"
#include "input-method-unstable-v2-client-protocol.h"
#include "text-input-unstable-v3-client-protocol.h"
#include "viewporter-client-protocol.h"
#include "virtual-keyboard-unstable-v1-client-protocol.h"
#include "wlr-layer-shell-unstable-v1-client-protocol.h"
#include "xdg-shell-client-protocol.h"

static struct wl_display* display;
static struct wl_compositor* compositor;
static struct wl_shm* shm;
static struct wl_seat* seat;
static struct wl_data_device_manager* data_manager;
static struct wl_output* output;
static struct xdg_wm_base* wm_base;
static struct ext_foreign_toplevel_list_v1* toplevel_list;
static struct ext_output_image_capture_source_manager_v1* output_sources;
static struct ext_foreign_toplevel_image_capture_source_manager_v1* toplevel_sources;
static struct ext_image_copy_capture_manager_v1* capture_manager;
static struct ext_session_lock_manager_v1* lock_manager;
static struct zwlr_layer_shell_v1* layer_shell;
static struct ext_background_effect_manager_v1* effect_manager;
static struct zwp_virtual_keyboard_manager_v1* keyboard_manager;
static struct wp_fractional_scale_manager_v1* scale_manager;
static struct wp_viewporter* viewporter;
static struct zwp_input_method_manager_v2* input_method_manager;
static struct zwp_text_input_manager_v3* text_input_manager;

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

static bool is_glass;
static struct wl_buffer* create_buffer(uint32_t width, uint32_t height, uint32_t fill){
    size_t size = (size_t)width * height * 4;
    int fd = memfd_create("client", MFD_CLOEXEC);
    if(fd < 0 || ftruncate(fd, size)) die("No memory");
    pixels = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if(pixels == MAP_FAILED) die("No memory");
    for(size_t i=0; i<(size_t)width * height; i++) pixels[i] = fill;
    struct wl_shm_pool* pool = wl_shm_create_pool(shm, fd, size);
    struct wl_buffer* buffer = wl_shm_pool_create_buffer(pool, 0, width, height, width * 4, is_glass ? WL_SHM_FORMAT_ARGB8888 : WL_SHM_FORMAT_XRGB8888);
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
        { &wl_data_device_manager_interface, (void**)&data_manager },
        { &wl_output_interface, (void**)&output },
        { &xdg_wm_base_interface, (void**)&wm_base },
        { &ext_foreign_toplevel_list_v1_interface, (void**)&toplevel_list },
        { &ext_output_image_capture_source_manager_v1_interface, (void**)&output_sources },
        { &ext_foreign_toplevel_image_capture_source_manager_v1_interface, (void**)&toplevel_sources },
        { &ext_image_copy_capture_manager_v1_interface, (void**)&capture_manager },
        { &ext_session_lock_manager_v1_interface, (void**)&lock_manager },
        { &zwlr_layer_shell_v1_interface, (void**)&layer_shell },
        { &ext_background_effect_manager_v1_interface, (void**)&effect_manager },
        { &zwp_virtual_keyboard_manager_v1_interface, (void**)&keyboard_manager },
        { &wp_fractional_scale_manager_v1_interface, (void**)&scale_manager },
        { &wp_viewporter_interface, (void**)&viewporter },
        { &zwp_input_method_manager_v2_interface, (void**)&input_method_manager },
        { &zwp_text_input_manager_v3_interface, (void**)&text_input_manager },
    };
    for(size_t i=0; i<sizeof(globals) / sizeof(globals[0]); i++){
        uint32_t max_version = globals[i].target == (void**)&compositor || globals[i].target == (void**)&wm_base ? 6 : globals[i].target == (void**)&seat ? 5 : 4;
        if(!strcmp(globals[i].interface->name, interface) && !*globals[i].target) *globals[i].target = wl_registry_bind(registry, name, globals[i].interface, version < max_version ? version : max_version);
    }
}
static const struct wl_registry_listener registry_listener = { .global = global, .global_remove = noop };

/* Window */
static int32_t toplevel_width, toplevel_height;
static bool toplevel_tiled, toplevel_suspended;
static bool is_composing; // The pattern is in the popup then, not in the window
static void toplevel_configure(void* data, struct xdg_toplevel* toplevel, int32_t width, int32_t height, struct wl_array* states){
    if(is_composing) return;
    toplevel_width = width;
    toplevel_height = height;
    toplevel_tiled = false;
    toplevel_suspended = false;
    uint32_t* state;
    wl_array_for_each(state, states){
        toplevel_tiled |= *state == XDG_TOPLEVEL_STATE_TILED_LEFT;
        toplevel_suspended |= *state == XDG_TOPLEVEL_STATE_SUSPENDED;
    }
}
static void toplevel_close(void* data, struct xdg_toplevel* toplevel){ closed = true; }
static const struct xdg_toplevel_listener toplevel_listener = { .configure = toplevel_configure, .close = toplevel_close, .configure_bounds = noop, .wm_capabilities = noop };

/* Without it, a size is of no use to clients which draw in pixels, e.g. mpv */
static int32_t preferred_scale;
static void surface_preferred_scale(void* data, struct wl_surface* scaled, int32_t scale){ preferred_scale = scale; }
static const struct wl_surface_listener scale_listener = { .enter = noop, .leave = noop, .preferred_buffer_scale = surface_preferred_scale, .preferred_buffer_transform = noop };

/* The pattern */
#define SCALE_UNIT 120
static struct wp_viewport* viewport;
static uint32_t exact_scale;
static void show_pattern(void){
    if(!exact_scale || toplevel_width <= 0 || toplevel_height <= 0) return;
    uint32_t width = (toplevel_width * exact_scale + SCALE_UNIT / 2) / SCALE_UNIT, height = (toplevel_height * exact_scale + SCALE_UNIT / 2) / SCALE_UNIT;
    struct wl_buffer* buffer = create_buffer(width, height, 0);
    for(uint32_t y=0; y<height; y++) for(uint32_t x=0; x<width; x++) pixels[y * width + x] = ((73 * x) & 255) << 16 | ((151 * y) & 255) << 8 | ((x ^ y ^ (x >> 8) * 29 ^ (y >> 8) * 53) & 255);
    wp_viewport_set_destination(viewport, toplevel_width, toplevel_height);
    wl_surface_attach(surface, buffer, 0, 0);
    wl_surface_damage_buffer(surface, 0, 0, width, height);
    wl_surface_commit(surface);
}
static void handle_exact_scale(void* data, struct wp_fractional_scale_v1* object, uint32_t scale){
    exact_scale = scale;
    show_pattern();
}
static const struct wp_fractional_scale_v1_listener exact_scale_listener = { .preferred_scale = handle_exact_scale };
static void request_exact_scale(void){
    viewport = wp_viewporter_get_viewport(viewporter, surface);
    wp_fractional_scale_v1_add_listener(wp_fractional_scale_manager_v1_get_fractional_scale(scale_manager, surface), &exact_scale_listener, NULL);
}

static bool is_slow;
static void surface_configure(void* data, struct xdg_surface* xdg_surface, uint32_t serial){
    if(toplevel_width > 0 && !preferred_scale) die("Got a size before the scale");
    xdg_surface_ack_configure(xdg_surface, serial);
    if(is_slow){
        /* Its size is known long before there is anything to display */
        is_slow = false;
        xdg_surface_set_window_geometry(xdg_surface, 0, 0, toplevel_width, toplevel_height);
        wl_surface_commit(surface);
        wl_display_flush(display);
        usleep(400000);
    }
    if(viewport) show_pattern();
    else show(toplevel_width > 0 ? toplevel_width : 100, toplevel_height > 0 ? toplevel_height : 100);
}
static const struct xdg_surface_listener surface_listener = { .configure = surface_configure };

static void ping(void* data, struct xdg_wm_base* base, uint32_t serial){ xdg_wm_base_pong(base, serial); }
static const struct xdg_wm_base_listener wm_base_listener = { .ping = ping };

static bool wants_pattern, wants_fullscreen;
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
    if(wants_fullscreen) xdg_toplevel_set_fullscreen(toplevel, NULL);
    if(wants_pattern) request_exact_scale();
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
static bool is_moving; // Until the end of the frame
static void pointer_motion(void* data, struct wl_pointer* pointer, uint32_t time, wl_fixed_t x, wl_fixed_t y){ printf("at %g %g\n", wl_fixed_to_double(x), wl_fixed_to_double(y)); is_moving = true; }
static void pointer_enter(void* data, struct wl_pointer* pointer, uint32_t serial, struct wl_surface* entered, wl_fixed_t x, wl_fixed_t y){ pointer_motion(data, pointer, 0, x, y); }
static void pointer_button(void* data, struct wl_pointer* pointer, uint32_t serial, uint32_t time, uint32_t button, uint32_t state){ printf("button %x %u\n", button, state); }
static void pointer_axis(void* data, struct wl_pointer* pointer, uint32_t time, uint32_t axis, wl_fixed_t value){ printf("axis %u %g%s\n", axis, wl_fixed_to_double(value), is_moving ? " while moving" : ""); }
static void pointer_frame(void* data, struct wl_pointer* pointer){ is_moving = false; }
static const struct wl_pointer_listener pointer_listener = { .enter = pointer_enter, .leave = noop, .motion = pointer_motion, .button = pointer_button, .axis = pointer_axis,
    .frame = pointer_frame, .axis_source = noop, .axis_stop = noop, .axis_discrete = noop };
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

static void icon_scale(void* data, struct wp_fractional_scale_v1* object, uint32_t scale){ printf("icon %g\n", scale / (double)SCALE_UNIT); }
static const struct wp_fractional_scale_v1_listener icon_scale_listener = { .preferred_scale = icon_scale };
static void drag_button(void* data, struct wl_pointer* pointer, uint32_t serial, uint32_t time, uint32_t button, uint32_t state){
    if(!state) return;
    struct wl_surface* icon = wl_compositor_create_surface(compositor);
    wl_data_device_start_drag(wl_data_device_manager_get_data_device(data_manager, seat), wl_data_device_manager_create_data_source(data_manager), surface, icon, serial);
    wp_fractional_scale_v1_add_listener(wp_fractional_scale_manager_v1_get_fractional_scale(scale_manager, icon), &icon_scale_listener, NULL);
    wl_surface_set_buffer_scale(icon, 2);
    wl_surface_offset(icon, -10, -5);
    show_on(icon, 0xffffff, 80, 40);
}
static const struct wl_pointer_listener drag_listener = { .enter = noop, .leave = noop, .motion = noop, .button = drag_button, .axis = noop,
    .frame = noop, .axis_source = noop, .axis_stop = noop, .axis_discrete = noop };

static void run_drag(void){
    setlinebuf(stdout);
    wl_pointer_add_listener(wl_seat_get_pointer(seat), &drag_listener, NULL);
    run_window();
}

/* Input method */
static void enter_text(void* data, struct zwp_text_input_v3* text_input, struct wl_surface* entered){
    zwp_text_input_v3_enable(text_input);
    zwp_text_input_v3_set_cursor_rectangle(text_input, 20, 20, 1, 20);
    zwp_text_input_v3_commit(text_input);
}
static const struct zwp_text_input_v3_listener text_input_listener = { .enter = enter_text, .leave = noop, .preedit_string = noop, .commit_string = noop,
    .delete_surrounding_text = noop, .done = noop };
static const struct zwp_input_method_v2_listener input_method_listener = { .activate = noop, .deactivate = noop, .surrounding_text = noop,
    .text_change_cause = noop, .content_type = noop, .done = noop, .unavailable = noop };

static void run_compose(void){
    open_toplevel();
    while(!toplevel_width) wl_display_dispatch(display);
    zwp_text_input_v3_add_listener(zwp_text_input_manager_v3_get_text_input(text_input_manager, seat), &text_input_listener, NULL);
    struct zwp_input_method_v2* input_method = zwp_input_method_manager_v2_get_input_method(input_method_manager, seat);
    zwp_input_method_v2_add_listener(input_method, &input_method_listener, NULL);
    wl_display_roundtrip(display);

    is_composing = true;
    toplevel_width = 200;
    toplevel_height = 100;
    surface = wl_compositor_create_surface(compositor);
    zwp_input_method_v2_get_input_popup_surface(input_method, surface);
    request_exact_scale();
    while(!closed && wl_display_dispatch(display) >= 0);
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

static bool drawn;
static void frame_done(void* data, struct wl_callback* callback, uint32_t time){ drawn = true; }
static const struct wl_callback_listener frame_done_listener = { .done = frame_done };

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
    struct pollfd fds[] = { { .fd = wl_display_get_fd(display), .events = POLLIN }, { .fd = -1, .events = POLLIN } };
    int toggled = signalfd(-1, &toggle, SFD_CLOEXEC);
    while(!pixels && wl_display_dispatch(display) >= 0);
    drawn = true;
    for(bool shown = false;;){
        fds[1].fd = drawn ? toggled : -1; // As toolkits do, not before the last frame is over
        wl_display_flush(display);
        if(poll(fds, 2, -1) < 0 || (fds[0].revents && wl_display_dispatch(display) < 0)) return;
        if(!fds[1].revents) continue;
        struct signalfd_siginfo info;
        if(read(fds[1].fd, &info, sizeof(info)) != sizeof(info)) die("No signal");
        shown = !shown;
        zwlr_layer_surface_v1_set_layer(layer_surface, shown ? ZWLR_LAYER_SHELL_V1_LAYER_OVERLAY : ZWLR_LAYER_SHELL_V1_LAYER_BACKGROUND);
        zwlr_layer_surface_v1_set_keyboard_interactivity(layer_surface, shown);
        drawn = false;
        wl_callback_add_listener(wl_surface_frame(surface), &frame_done_listener, NULL);
        wl_surface_commit(surface);
    }
}

static void print_capabilities(void* data, struct ext_background_effect_manager_v1* manager, uint32_t flags){ printf("capabilities %u\n", flags); }
static const struct ext_background_effect_manager_v1_listener effect_listener = { .capabilities = print_capabilities };

/* 600x400 at 300, 200, the corners are lines of a circle */
#define BOX_RADIUS 20
static struct wl_region* create_box(void){
    struct wl_region* region = wl_compositor_create_region(compositor);
    wl_region_add(region, 300, 200 + BOX_RADIUS, 600, 400 - 2 * BOX_RADIUS);
    for(int y=0; y<BOX_RADIUS; y++){
        int inset = 0;
        while((BOX_RADIUS - inset) * (BOX_RADIUS - inset) + (BOX_RADIUS - y) * (BOX_RADIUS - y) > BOX_RADIUS * BOX_RADIUS) inset++;
        wl_region_add(region, 300 + inset, 200 + y, 600 - 2 * inset, 1);
        wl_region_add(region, 300 + inset, 599 - y, 600 - 2 * inset, 1);
    }
    return region;
}

static void run_glass(void){
    setlinebuf(stdout);
    is_glass = true;
    ext_background_effect_manager_v1_add_listener(effect_manager, &effect_listener, NULL);
    struct zwlr_layer_surface_v1* layer_surface = create_layer();
    zwlr_layer_surface_v1_set_layer(layer_surface, ZWLR_LAYER_SHELL_V1_LAYER_OVERLAY);
    zwlr_layer_surface_v1_set_anchor(layer_surface, ZWLR_LAYER_SURFACE_V1_ANCHOR_TOP | ZWLR_LAYER_SURFACE_V1_ANCHOR_BOTTOM |
            ZWLR_LAYER_SURFACE_V1_ANCHOR_LEFT | ZWLR_LAYER_SURFACE_V1_ANCHOR_RIGHT);
    struct ext_background_effect_surface_v1* effect = ext_background_effect_manager_v1_get_background_effect(effect_manager, surface);
    ext_background_effect_surface_v1_set_blur_region(effect, create_box());
    wl_surface_commit(surface);

    sigset_t next;
    sigemptyset(&next);
    sigaddset(&next, SIGUSR1);
    sigprocmask(SIG_BLOCK, &next, NULL);
    struct pollfd fds[] = { { .fd = wl_display_get_fd(display), .events = POLLIN }, { .fd = signalfd(-1, &next, SFD_CLOEXEC), .events = POLLIN } };
    for(int step=0;;){
        wl_display_flush(display);
        if(poll(fds, 2, -1) < 0 || (fds[0].revents && wl_display_dispatch(display) < 0)) return;
        if(!fds[1].revents) continue;
        struct signalfd_siginfo info;
        if(read(fds[1].fd, &info, sizeof(info)) != sizeof(info)) die("No signal");
        if(step == 2) ext_background_effect_surface_v1_destroy(effect);
        else ext_background_effect_surface_v1_set_blur_region(effect, step == 0 ? NULL : create_box());
        wl_surface_commit(surface);
        step++;
    }
}

static void run_tiny(void){
    zwlr_layer_surface_v1_set_size(create_layer(), 1, 1);
    wl_surface_commit(surface);
    while(!pixels && wl_display_dispatch(display) >= 0);
    wl_callback_add_listener(wl_surface_frame(surface), &frame_done_listener, NULL);
    wl_surface_commit(surface);
    while(!drawn && wl_display_dispatch(display) >= 0);
}

static void run_frames(void){
    setlinebuf(stdout);
    color = 0x808080;
    open_toplevel();
    while(!pixels && wl_display_dispatch(display) >= 0);
    drawn = true;
    for(bool suspended = false; !closed;){
        if(drawn){
            drawn = false;
            wl_callback_add_listener(wl_surface_frame(surface), &frame_done_listener, NULL);
            wl_surface_commit(surface);
        }
        if(wl_display_dispatch(display) < 0) return;
        if(drawn) puts("frame");
        if(suspended != toplevel_suspended) puts(toplevel_suspended ? "suspended" : "resumed");
        suspended = toplevel_suspended;
    }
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

static void capture(struct ext_image_capture_source_v1* source, bool middle, const char* path){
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
    if(path){
        FILE* file = fopen(path, "w");
        if(!file || fwrite(pixels, (size_t)capture_width * capture_height * 4, 1, file) != 1 || fclose(file)) die("Could not write");
    }
    printf("%ux%u %06x\n", capture_width, capture_height, pixels[at] & 0xffffff);
}

/* Keyboard */
static xkb_keycode_t find_key(struct xkb_keymap* keymap, const char* name){
    xkb_keysym_t wanted = xkb_keysym_from_name(name, XKB_KEYSYM_NO_FLAGS);
    const xkb_keysym_t* found;
    for(xkb_keycode_t key = xkb_keymap_min_keycode(keymap); key <= xkb_keymap_max_keycode(keymap); key++){
        if(xkb_keymap_key_get_syms_by_level(keymap, key, 0, 0, &found) == 1 && *found == wanted) return key;
    }
    die("No such key");
    return 0;
}

static void press_keys(int n, char** names){
    struct xkb_context* context = xkb_context_new(XKB_CONTEXT_NO_FLAGS);
    struct xkb_keymap* keymap = xkb_keymap_new_from_names(context, &(struct xkb_rule_names){ .layout = "us" }, XKB_KEYMAP_COMPILE_NO_FLAGS);
    char* text = xkb_keymap_get_as_string(keymap, XKB_KEYMAP_FORMAT_TEXT_V1);
    size_t size = strlen(text) + 1;
    int fd = memfd_create("keymap", MFD_CLOEXEC);
    if(write(fd, text, size) != (ssize_t)size) die("No keymap");

    struct zwp_virtual_keyboard_v1* keyboard = zwp_virtual_keyboard_manager_v1_create_virtual_keyboard(keyboard_manager, seat);
    zwp_virtual_keyboard_v1_keymap(keyboard, WL_KEYBOARD_KEYMAP_FORMAT_XKB_V1, fd, size);
    uint32_t logo = 1u << xkb_keymap_mod_get_index(keymap, XKB_MOD_NAME_LOGO);
    for(int i=0; i<n; i++){
        bool with_logo = !strncmp(names[i], "L-", 2);
        uint32_t key = find_key(keymap, names[i] + 2 * with_logo) - 8;
        zwp_virtual_keyboard_v1_modifiers(keyboard, with_logo ? logo : 0, 0, 0, 0);
        zwp_virtual_keyboard_v1_key(keyboard, 0, key, WL_KEYBOARD_KEY_STATE_PRESSED);
        zwp_virtual_keyboard_v1_key(keyboard, 0, key, WL_KEYBOARD_KEY_STATE_RELEASED);
        zwp_virtual_keyboard_v1_modifiers(keyboard, 0, 0, 0, 0);
        wl_display_roundtrip(display);
    }
    zwp_virtual_keyboard_v1_destroy(keyboard);
    wl_display_roundtrip(display);
    free(text);
    xkb_keymap_unref(keymap);
    xkb_context_unref(context);
}

/* Lock */
static bool locked;
static void on_locked(void* data, struct ext_session_lock_v1* lock){ locked = true; }
static void on_finished(void* data, struct ext_session_lock_v1* lock){ die("Lock refused"); }
static const struct ext_session_lock_v1_listener lock_listener = { .locked = on_locked, .finished = on_finished };
static void lock_configure(void* data, struct ext_session_lock_surface_v1* lock_surface, uint32_t serial, uint32_t width, uint32_t height){
    ext_session_lock_surface_v1_ack_configure(lock_surface, serial);
    toplevel_width = width;
    toplevel_height = height;
    if(viewport) show_pattern();
    else show(width, height);
}
static const struct ext_session_lock_surface_v1_listener lock_surface_listener = { .configure = lock_configure };

static void run_lock(void){
    sigaction(SIGTERM, &(struct sigaction){ .sa_handler = handle_signal }, NULL);
    struct ext_session_lock_v1* lock = ext_session_lock_manager_v1_lock(lock_manager);
    ext_session_lock_v1_add_listener(lock, &lock_listener, NULL);
    surface = wl_compositor_create_surface(compositor);
    struct ext_session_lock_surface_v1* lock_surface = ext_session_lock_v1_get_lock_surface(lock, surface, output);
    ext_session_lock_surface_v1_add_listener(lock_surface, &lock_surface_listener, NULL);
    if(wants_pattern) request_exact_scale();
    wl_display_roundtrip(display);
    wl_display_roundtrip(display);
    if(!locked) die("Not locked");
    while(!signalled && wl_display_roundtrip(display) >= 0) usleep(10000);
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
    }else if(!strcmp(argv[1], "slow") && argc == 3){
        title = argv[2];
        is_slow = true;
        run_window();
    }else if(!strcmp(argv[1], "fullscreen") && argc == 3){
        title = argv[2];
        color = 0x808080;
        wants_fullscreen = true;
        run_window();
    }else if(!strcmp(argv[1], "pattern") && argc == 3){
        title = argv[2];
        wants_pattern = true;
        run_window();
    }else if(!strcmp(argv[1], "popup") && argc == 4){
        title = argv[2];
        color = strtoul(argv[3], NULL, 16);
        run_popup();
    }else if(!strcmp(argv[1], "frames") && argc == 3){
        title = argv[2];
        run_frames();
    }else if(!strcmp(argv[1], "input") && argc == 3){
        title = argv[2];
        run_input();
    }else if(!strcmp(argv[1], "drag") && argc == 3){
        title = argv[2];
        run_drag();
    }else if(!strcmp(argv[1], "capture") && argc == 3){
        title = argv[2];
        ext_foreign_toplevel_list_v1_add_listener(toplevel_list, &list_listener, NULL);
        wl_display_roundtrip(display);
        wl_display_roundtrip(display);
        if(!found) die("No such window");
        capture(ext_foreign_toplevel_image_capture_source_manager_v1_create_source(toplevel_sources, found), true, NULL);
    }else if(!strcmp(argv[1], "wallpaper") && argc == 3){
        color = strtoul(argv[2], NULL, 16);
        run_wallpaper();
    }else if(!strcmp(argv[1], "launcher")){
        run_launcher();
    }else if(!strcmp(argv[1], "press")){
        press_keys(argc - 2, argv + 2);
    }else if(!strcmp(argv[1], "glass")){
        run_glass();
    }else if(!strcmp(argv[1], "tiny")){
        run_tiny();
    }else if(!strcmp(argv[1], "capture-output")){
        capture(ext_output_image_capture_source_manager_v1_create_source(output_sources, output), false, argc > 2 ? argv[2] : NULL);
    }else if(!strcmp(argv[1], "lock") && argc == 3){
        color = strtoul(argv[2], NULL, 16);
        run_lock();
    }else if(!strcmp(argv[1], "lock-pattern")){
        wants_pattern = true;
        run_lock();
    }else if(!strcmp(argv[1], "compose") && argc == 3){
        title = argv[2];
        run_compose();
    }else{
        die("Invalid arguments");
    }
    return EXIT_SUCCESS;
}
