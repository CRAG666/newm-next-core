#define _POSIX_C_SOURCE 200809L

#include <assert.h>
#include <math.h>
#include <stdlib.h>
#include <wlr/types/wlr_output_layout.h>
#include <wlr/types/wlr_session_lock_v1.h>
#include <wlr/util/log.h>

#include "wm/wm.h"
#include "wm/wm_ipc.h"
#include "wm/wm_layout.h"
#include "wm/wm_output.h"
#include "wm/wm_renderer.h"
#include "wm/wm_seat.h"
#include "wm/wm_server.h"
#include "wm/wm_session_lock.h"
#include "wm/wm_view.h"

struct wm_session_lock_surface {
    struct wl_list link; // wm_session_lock::surfaces
    struct wm_session_lock* parent;
    struct wlr_session_lock_surface_v1* wlr_surface;

    struct wl_listener map;
    struct wl_listener commit;
    struct wl_listener destroy;
};

static void focus_any(struct wm_session_lock* lock){
    struct wm_session_lock_surface* surface;
    wl_list_for_each(surface, &lock->surfaces, link){
        if(!surface->wlr_surface->surface->mapped) continue;
        wm_seat_focus_surface(lock->wm_server->wm_seat, surface->wlr_surface->surface);
        return;
    }
}

static void surface_handle_map(struct wl_listener* listener, void* data){
    struct wm_session_lock_surface* surface = wl_container_of(listener, surface, map);
    struct wlr_surface* focused = surface->parent->wm_server->wm_seat->wlr_seat->keyboard_state.focused_surface;
    if(!focused) wm_seat_focus_surface(surface->parent->wm_server->wm_seat, surface->wlr_surface->surface);
}

static void surface_handle_commit(struct wl_listener* listener, void* data){
    struct wm_session_lock_surface* surface = wl_container_of(listener, surface, commit);
    struct wm_output* output = wm_layout_find_output(surface->parent->wm_server->wm_layout, -1, surface->wlr_surface->output);
    if(!output) return;
    wm_layout_announce_output(output, surface->wlr_surface->surface); // Subsurfaces are possibly new
    wm_output_damage_whole(output);
}

static void surface_handle_destroy(struct wl_listener* listener, void* data){
    struct wm_session_lock_surface* surface = wl_container_of(listener, surface, destroy);
    struct wm_session_lock* lock = surface->parent;

    wl_list_remove(&surface->link);
    wl_list_remove(&surface->map.link);
    wl_list_remove(&surface->commit.link);
    wl_list_remove(&surface->destroy.link);
    free(surface);

    wm_layout_damage_whole(lock->wm_server->wm_layout);
    if(lock->active) focus_any(lock);
}

static void configure(struct wm_session_lock_surface* surface){
    struct wlr_box box;
    wlr_output_layout_get_box(surface->parent->wm_server->wm_layout->wlr_output_layout, surface->wlr_surface->output, &box);
    struct wm_output* output = wm_layout_find_output(surface->parent->wm_server->wm_layout, -1, surface->wlr_surface->output);
    if(output) wm_layout_announce_output(output, surface->wlr_surface->surface);
    if(!wlr_box_empty(&box)) wlr_session_lock_surface_v1_configure(surface->wlr_surface, box.width, box.height);
}

static void handle_new_surface(struct wl_listener* listener, void* data){
    struct wm_session_lock* lock = wl_container_of(listener, lock, new_surface);

    struct wm_session_lock_surface* surface = calloc(1, sizeof(struct wm_session_lock_surface));
    assert(surface);
    surface->parent = lock;
    surface->wlr_surface = data;
    wl_list_insert(&lock->surfaces, &surface->link);

    surface->map.notify = surface_handle_map;
    wl_signal_add(&surface->wlr_surface->surface->events.map, &surface->map);
    surface->commit.notify = surface_handle_commit;
    wl_signal_add(&surface->wlr_surface->surface->events.commit, &surface->commit);
    surface->destroy.notify = surface_handle_destroy;
    wl_signal_add(&surface->wlr_surface->events.destroy, &surface->destroy);

    configure(surface);
}

static void release_client(struct wm_session_lock* lock){
    if(!lock->lock) return;
    wl_list_remove(&lock->new_surface.link);
    wl_list_remove(&lock->unlock.link);
    wl_list_remove(&lock->destroy.link);
    lock->lock = NULL;
}

/* If it accepts it. 0 for the topmost one which does */
static bool focus_window(struct wm_session_lock* lock, uint64_t id){
    struct wm_seat* seat = lock->wm_server->wm_seat;
    struct wm_content* content;
    wl_list_for_each(content, &lock->wm_server->wm_contents, link){
        if(!wm_content_is_view(content)) continue;
        struct wm_view* view = wl_container_of(content, view, super);
        if(!view->mapped || !view->accepts_input || (id && view->id != id)) continue;
        wm_view_focus(view, seat);
        if(seat->wlr_seat->keyboard_state.focused_surface) return true;
    }
    return false;
}

static void handle_unlock(struct wl_listener* listener, void* data){
    struct wm_session_lock* lock = wl_container_of(listener, lock, unlock);
    wlr_log(WLR_INFO, "Session unlocked");

    release_client(lock);
    lock->active = false;
    wm_ipc_lock_event(lock->wm_server);
    wm_seat_clear_focus(lock->wm_server->wm_seat);

    if(!focus_window(lock, lock->window_before)) focus_window(lock, 0);
    wm_layout_damage_whole(lock->wm_server->wm_layout);
    wm_callback_session_lock(false);
}

static void handle_destroy(struct wl_listener* listener, void* data){
    struct wm_session_lock* lock = wl_container_of(listener, lock, destroy);
    wlr_log(WLR_ERROR, "Lock client is gone without unlocking - staying locked");
    release_client(lock);
    wm_layout_damage_whole(lock->wm_server->wm_layout);
    wm_callback_session_lock(true);
}

static void handle_new_lock(struct wl_listener* listener, void* data){
    struct wm_session_lock* lock = wl_container_of(listener, lock, new_lock);
    struct wlr_session_lock_v1* wlr_lock = data;

    if(lock->lock){
        wlr_session_lock_v1_destroy(wlr_lock);
        return;
    }

    wlr_log(WLR_INFO, "Session locked");
    wm_seat_kill_seatop(lock->wm_server->wm_seat);
    if(!lock->active) lock->window_before = lock->wm_server->wm_seat->active_window; // Not if the client before has crashed
    wm_seat_clear_focus(lock->wm_server->wm_seat);
    lock->active = true;
    lock->lock = wlr_lock;

    lock->new_surface.notify = handle_new_surface;
    wl_signal_add(&wlr_lock->events.new_surface, &lock->new_surface);
    lock->unlock.notify = handle_unlock;
    wl_signal_add(&wlr_lock->events.unlock, &lock->unlock);
    lock->destroy.notify = handle_destroy;
    wl_signal_add(&wlr_lock->events.destroy, &lock->destroy);

    wm_layout_damage_whole(lock->wm_server->wm_layout);
    wlr_session_lock_v1_send_locked(wlr_lock);
    wm_ipc_lock_event(lock->wm_server);
    wm_callback_session_lock(true);
}

void wm_session_lock_init(struct wm_session_lock* lock, struct wm_server* server){
    lock->wm_server = server;
    wl_list_init(&lock->surfaces);

    lock->manager = wlr_session_lock_manager_v1_create(server->wl_display);
    assert(lock->manager);
    lock->new_lock.notify = handle_new_lock;
    wl_signal_add(&lock->manager->events.new_lock, &lock->new_lock);
}

void wm_session_lock_destroy(struct wm_session_lock* lock){
    release_client(lock);
    wl_list_remove(&lock->new_lock.link);
}

struct render_data {
    struct wm_output* output;
    pixman_region32_t* damage;
    struct timespec now;
};

static void render_surface(struct wlr_surface* surface, int sx, int sy, void* data){
    struct render_data* rdata = data;
    struct wlr_texture* texture = wlr_surface_get_texture(surface);
    if(!texture) return;

    double scale = rdata->output->wlr_output->scale;
    struct wlr_box box = {
        .x = round(sx * scale),
        .y = round(sy * scale),
        .width = round(surface->current.width * scale),
        .height = round(surface->current.height * scale)
    };
    wm_renderer_render_texture_at(rdata->output->wm_server->wm_renderer, rdata->damage, surface, texture, &box, 1., &box, 0., 0.);
    wlr_surface_send_frame_done(surface, &rdata->now);
}

void wm_session_lock_render(struct wm_session_lock* lock, struct wm_output* output, pixman_region32_t* damage, struct timespec now){
    wm_renderer_to_buffer(output->wm_server->wm_renderer, wm_renderer_first_buffer(output->wm_server->wm_renderer));
    wm_renderer_clear(output->wm_server->wm_renderer, damage, (float[]){ 0., 0., 0., 1. });

    struct render_data data = { .output = output, .damage = damage, .now = now };
    struct wm_session_lock_surface* surface;
    wl_list_for_each(surface, &lock->surfaces, link){
        if(surface->wlr_surface->output != output->wlr_output || !surface->wlr_surface->surface->mapped) continue;
        wlr_surface_for_each_surface(surface->wlr_surface->surface, render_surface, &data);
    }
}

void wm_session_lock_layout_change(struct wm_session_lock* lock){
    struct wm_session_lock_surface* surface;
    wl_list_for_each(surface, &lock->surfaces, link) configure(surface);
}

bool wm_session_lock_owns(struct wm_session_lock* lock, struct wlr_surface* surface){
    return wlr_session_lock_surface_v1_try_from_wlr_surface(wlr_surface_get_root_surface(surface)) != NULL;
}

struct wlr_surface* wm_session_lock_surface_at(struct wm_session_lock* lock, double x, double y, double* sx, double* sy){
    struct wlr_output_layout* layout = lock->wm_server->wm_layout->wlr_output_layout;
    struct wlr_output* output = wlr_output_layout_output_at(layout, x, y);
    if(!output) return NULL;
    wlr_output_layout_output_coords(layout, output, &x, &y);

    struct wm_session_lock_surface* surface;
    wl_list_for_each(surface, &lock->surfaces, link){
        if(surface->wlr_surface->output != output || !surface->wlr_surface->surface->mapped) continue;
        return wlr_surface_surface_at(surface->wlr_surface->surface, x, y, sx, sy);
    }
    return NULL;
}
