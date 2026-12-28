/*
 * client window <title> <rrggbb>    A window in a single color, until it is closed
 * client capture <title>            Prints the color in the middle of the window, captured by ext-image-copy-capture
 * client capture-output             The same at 10, 10 of the first output
 * client lock <rrggbb>              Locks the session until SIGTERM, then unlocks
 */
#define _GNU_SOURCE

#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>
#include <wayland-client.h>

#include "ext-foreign-toplevel-list-v1-client-protocol.h"
#include "ext-image-capture-source-v1-client-protocol.h"
#include "ext-image-copy-capture-v1-client-protocol.h"
#include "ext-session-lock-v1-client-protocol.h"
#include "xdg-shell-client-protocol.h"

static struct wl_display* display;
static struct wl_compositor* compositor;
static struct wl_shm* shm;
static struct wl_output* output;
static struct xdg_wm_base* wm_base;
static struct ext_foreign_toplevel_list_v1* toplevel_list;
static struct ext_output_image_capture_source_manager_v1* output_sources;
static struct ext_foreign_toplevel_image_capture_source_manager_v1* toplevel_sources;
static struct ext_image_copy_capture_manager_v1* capture_manager;
static struct ext_session_lock_manager_v1* lock_manager;

static const char* title;
static uint32_t color;
static struct wl_surface* surface;
static uint32_t* pixels;
static bool closed;

static void noop(){}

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

static void show(uint32_t width, uint32_t height){
    wl_surface_attach(surface, create_buffer(width, height, color), 0, 0);
    wl_surface_damage_buffer(surface, 0, 0, width, height);
    wl_surface_commit(surface);
}

static void global(void* data, struct wl_registry* registry, uint32_t name, const char* interface, uint32_t version){
    const struct { const struct wl_interface* interface; void** target; } globals[] = {
        { &wl_compositor_interface, (void**)&compositor },
        { &wl_shm_interface, (void**)&shm },
        { &wl_output_interface, (void**)&output },
        { &xdg_wm_base_interface, (void**)&wm_base },
        { &ext_foreign_toplevel_list_v1_interface, (void**)&toplevel_list },
        { &ext_output_image_capture_source_manager_v1_interface, (void**)&output_sources },
        { &ext_foreign_toplevel_image_capture_source_manager_v1_interface, (void**)&toplevel_sources },
        { &ext_image_copy_capture_manager_v1_interface, (void**)&capture_manager },
        { &ext_session_lock_manager_v1_interface, (void**)&lock_manager },
    };
    for(size_t i=0; i<sizeof(globals) / sizeof(globals[0]); i++){
        if(!strcmp(globals[i].interface->name, interface) && !*globals[i].target) *globals[i].target = wl_registry_bind(registry, name, globals[i].interface, version < 4 ? version : 4);
    }
}
static const struct wl_registry_listener registry_listener = { .global = global, .global_remove = noop };

/* Window */
static int32_t toplevel_width, toplevel_height;
static void toplevel_configure(void* data, struct xdg_toplevel* toplevel, int32_t width, int32_t height, struct wl_array* states){
    toplevel_width = width;
    toplevel_height = height;
}
static void toplevel_close(void* data, struct xdg_toplevel* toplevel){ closed = true; }
static const struct xdg_toplevel_listener toplevel_listener = { .configure = toplevel_configure, .close = toplevel_close, .configure_bounds = noop, .wm_capabilities = noop };

static void surface_configure(void* data, struct xdg_surface* xdg_surface, uint32_t serial){
    xdg_surface_ack_configure(xdg_surface, serial);
    show(toplevel_width > 0 ? toplevel_width : 100, toplevel_height > 0 ? toplevel_height : 100);
}
static const struct xdg_surface_listener surface_listener = { .configure = surface_configure };

static void ping(void* data, struct xdg_wm_base* base, uint32_t serial){ xdg_wm_base_pong(base, serial); }
static const struct xdg_wm_base_listener wm_base_listener = { .ping = ping };

static void run_window(void){
    xdg_wm_base_add_listener(wm_base, &wm_base_listener, NULL);
    surface = wl_compositor_create_surface(compositor);
    struct xdg_surface* xdg_surface = xdg_wm_base_get_xdg_surface(wm_base, surface);
    xdg_surface_add_listener(xdg_surface, &surface_listener, NULL);
    struct xdg_toplevel* toplevel = xdg_surface_get_toplevel(xdg_surface);
    xdg_toplevel_add_listener(toplevel, &toplevel_listener, NULL);
    xdg_toplevel_set_title(toplevel, title);
    xdg_toplevel_set_app_id(toplevel, "newm-test");
    wl_surface_commit(surface);
    while(!closed && wl_display_dispatch(display) >= 0);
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

static volatile sig_atomic_t terminated;
static void handle_term(int signal){ terminated = 1; }

static void run_lock(void){
    sigaction(SIGTERM, &(struct sigaction){ .sa_handler = handle_term }, NULL);
    struct ext_session_lock_v1* lock = ext_session_lock_manager_v1_lock(lock_manager);
    ext_session_lock_v1_add_listener(lock, &lock_listener, NULL);
    surface = wl_compositor_create_surface(compositor);
    struct ext_session_lock_surface_v1* lock_surface = ext_session_lock_v1_get_lock_surface(lock, surface, output);
    ext_session_lock_surface_v1_add_listener(lock_surface, &lock_surface_listener, NULL);
    wl_display_roundtrip(display);
    wl_display_roundtrip(display);
    if(!locked) die("Not locked");
    while(!terminated) pause();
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
    }else if(!strcmp(argv[1], "capture") && argc == 3){
        title = argv[2];
        ext_foreign_toplevel_list_v1_add_listener(toplevel_list, &list_listener, NULL);
        wl_display_roundtrip(display);
        wl_display_roundtrip(display);
        if(!found) die("No such window");
        capture(ext_foreign_toplevel_image_capture_source_manager_v1_create_source(toplevel_sources, found), true);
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
