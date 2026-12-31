#define _POSIX_C_SOURCE 200809L

#include <stdlib.h>
#include <wlr/types/wlr_ext_foreign_toplevel_list_v1.h>
#include <wlr/types/wlr_ext_image_capture_source_v1.h>
#include <wlr/types/wlr_foreign_toplevel_management_v1.h>
#include <wlr/types/wlr_scene.h>

#include "wm/wm.h"
#include "wm/wm_foreign_toplevel.h"
#include "wm/wm_ipc.h"
#include "wm/wm_protocols.h"
#include "wm/wm_renderer.h"
#include "wm/wm_server.h"
#include "wm/wm_view.h"

static void update_info(struct wm_foreign_toplevel* toplevel){
    const char *title, *app_id, *role;
    wm_view_get_info(toplevel->view, &title, &app_id, &role);
    if(!title) title = "";
    if(!app_id) app_id = "";

    wlr_foreign_toplevel_handle_v1_set_title(toplevel->wlr_handle, title);
    wlr_foreign_toplevel_handle_v1_set_app_id(toplevel->wlr_handle, app_id);
    wlr_ext_foreign_toplevel_handle_v1_update_state(toplevel->ext_handle,
            &(struct wlr_ext_foreign_toplevel_handle_v1_state){ .title = title, .app_id = app_id });
}

static void handle_set_title(struct wl_listener* listener, void* data){
    struct wm_foreign_toplevel* toplevel = wl_container_of(listener, toplevel, set_title);
    update_info(toplevel);
    wm_ipc_window_event(toplevel->view, "title");
    wm_callback_view_event(toplevel->view, "title");
}

static void handle_set_app_id(struct wl_listener* listener, void* data){
    struct wm_foreign_toplevel* toplevel = wl_container_of(listener, toplevel, set_app_id);
    update_info(toplevel);
}

static void handle_request_activate(struct wl_listener* listener, void* data){
    struct wm_foreign_toplevel* toplevel = wl_container_of(listener, toplevel, request_activate);
    wm_callback_view_event(toplevel->view, "request_activate");
}

static void handle_request_close(struct wl_listener* listener, void* data){
    struct wm_foreign_toplevel* toplevel = wl_container_of(listener, toplevel, request_close);
    wm_view_request_close(toplevel->view);
}

static void handle_request_fullscreen(struct wl_listener* listener, void* data){
    struct wm_foreign_toplevel* toplevel = wl_container_of(listener, toplevel, request_fullscreen);
    struct wlr_foreign_toplevel_handle_v1_fullscreen_event* event = data;
    wm_callback_view_event(toplevel->view, event->fullscreen ? "request_fullscreen" : "request_nofullscreen");
}

static void handle_request_maximize(struct wl_listener* listener, void* data){
    struct wm_foreign_toplevel* toplevel = wl_container_of(listener, toplevel, request_maximize);
    wm_callback_view_event(toplevel->view, "request_maximize");
}

static void handle_capture_source_destroy(struct wl_listener* listener, void* data){
    struct wm_foreign_toplevel* toplevel = wl_container_of(listener, toplevel, capture_source_destroy);
    wl_list_remove(&toplevel->capture_source_destroy.link);
    toplevel->capture_source = NULL;
}

void wm_foreign_toplevel_create(struct wm_view* view, struct wl_signal* set_title, struct wl_signal* set_app_id){
    if(view->foreign_toplevel) return;

    struct wm_protocols* protocols = view->super.wm_server->wm_protocols;
    struct wm_foreign_toplevel* toplevel = calloc(1, sizeof(struct wm_foreign_toplevel));
    if(!toplevel) return;

    toplevel->view = view;
    toplevel->wlr_handle = wlr_foreign_toplevel_handle_v1_create(protocols->foreign_toplevel_manager);
    toplevel->ext_handle = wlr_ext_foreign_toplevel_handle_v1_create(protocols->foreign_toplevel_list,
            &(struct wlr_ext_foreign_toplevel_handle_v1_state){ .title = "", .app_id = "" });
    if(!toplevel->wlr_handle || !toplevel->ext_handle){
        if(toplevel->wlr_handle) wlr_foreign_toplevel_handle_v1_destroy(toplevel->wlr_handle);
        if(toplevel->ext_handle) wlr_ext_foreign_toplevel_handle_v1_destroy(toplevel->ext_handle);
        free(toplevel);
        return;
    }
    toplevel->ext_handle->data = toplevel;
    view->foreign_toplevel = toplevel;

    toplevel->set_title.notify = handle_set_title;
    wl_signal_add(set_title, &toplevel->set_title);
    toplevel->set_app_id.notify = handle_set_app_id;
    wl_signal_add(set_app_id, &toplevel->set_app_id);
    toplevel->request_activate.notify = handle_request_activate;
    wl_signal_add(&toplevel->wlr_handle->events.request_activate, &toplevel->request_activate);
    toplevel->request_close.notify = handle_request_close;
    wl_signal_add(&toplevel->wlr_handle->events.request_close, &toplevel->request_close);
    toplevel->request_fullscreen.notify = handle_request_fullscreen;
    wl_signal_add(&toplevel->wlr_handle->events.request_fullscreen, &toplevel->request_fullscreen);
    toplevel->request_maximize.notify = handle_request_maximize;
    wl_signal_add(&toplevel->wlr_handle->events.request_maximize, &toplevel->request_maximize);
    toplevel->capture_source_destroy.notify = handle_capture_source_destroy;

    update_info(toplevel);
    wm_foreign_toplevel_update_state(view);
    wm_ipc_window_event(view, "new");
}

void wm_foreign_toplevel_destroy(struct wm_view* view){
    struct wm_foreign_toplevel* toplevel = view->foreign_toplevel;
    if(!toplevel) return;
    view->foreign_toplevel = NULL;
    wm_ipc_window_event(view, "close");
    wm_callback_view_event(view, "close");

    wl_list_remove(&toplevel->set_title.link);
    wl_list_remove(&toplevel->set_app_id.link);
    wl_list_remove(&toplevel->request_activate.link);
    wl_list_remove(&toplevel->request_close.link);
    wl_list_remove(&toplevel->request_fullscreen.link);
    wl_list_remove(&toplevel->request_maximize.link);

    /* Destroys the source as well */
    if(toplevel->capture_scene) wlr_scene_node_destroy(&toplevel->capture_scene->tree.node);

    wlr_foreign_toplevel_handle_v1_destroy(toplevel->wlr_handle);
    wlr_ext_foreign_toplevel_handle_v1_destroy(toplevel->ext_handle);
    free(toplevel);
}

void wm_foreign_toplevel_update_state(struct wm_view* view){
    if(!view->foreign_toplevel) return;

    struct wlr_foreign_toplevel_handle_v1* handle = view->foreign_toplevel->wlr_handle;
    bool focused = wm_view_is_focused(view);
    bool gained_focus = focused && !(handle->state & WLR_FOREIGN_TOPLEVEL_HANDLE_V1_STATE_ACTIVATED);
    bool fullscreen_changed = view->fullscreen != !!(handle->state & WLR_FOREIGN_TOPLEVEL_HANDLE_V1_STATE_FULLSCREEN);
    wlr_foreign_toplevel_handle_v1_set_activated(handle, focused);
    wlr_foreign_toplevel_handle_v1_set_fullscreen(handle, view->fullscreen);
    wlr_foreign_toplevel_handle_v1_set_maximized(handle, view->maximized);
    if(gained_focus) wm_ipc_window_event(view, "focus");
    if(fullscreen_changed) wm_ipc_window_event(view, "fullscreen");
}

void wm_foreign_toplevel_update_output(struct wm_view* view, struct wlr_output* output, bool enter){
    if(!view->foreign_toplevel) return;

    if(enter){
        wlr_foreign_toplevel_handle_v1_output_enter(view->foreign_toplevel->wlr_handle, output);
    }else{
        wlr_foreign_toplevel_handle_v1_output_leave(view->foreign_toplevel->wlr_handle, output);
    }
}

bool wm_foreign_toplevel_is_captured(const struct wm_view* view){
    /* The source stays for the next time, only sessions listen to it */
    struct wlr_ext_image_capture_source_v1* source = view->foreign_toplevel ? view->foreign_toplevel->capture_source : NULL;
    return source && !wl_list_empty(&source->events.frame.listener_list);
}

struct wlr_ext_image_capture_source_v1* wm_foreign_toplevel_get_capture_source(struct wm_foreign_toplevel* toplevel){
    struct wm_view* view = toplevel->view;
    wm_view_wake(view);
    if(toplevel->capture_source) return toplevel->capture_source;

    struct wm_server* server = view->super.wm_server;
    if(!toplevel->capture_scene){
        toplevel->capture_scene = wlr_scene_create();
        if(!toplevel->capture_scene) return NULL;
        if(!(*view->vtable->add_to_scene)(view, &toplevel->capture_scene->tree)){
            wlr_scene_node_destroy(&toplevel->capture_scene->tree.node);
            toplevel->capture_scene = NULL;
            return NULL;
        }
    }

    toplevel->capture_source = wlr_ext_image_capture_source_v1_create_with_scene_node(&toplevel->capture_scene->tree.node,
            server->wl_event_loop, server->wlr_allocator, server->wm_renderer->wlr_renderer);
    if(toplevel->capture_source) wl_signal_add(&toplevel->capture_source->events.destroy, &toplevel->capture_source_destroy);
    return toplevel->capture_source;
}
