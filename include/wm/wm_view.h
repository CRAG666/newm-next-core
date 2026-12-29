#ifndef WM_VIEW_H
#define WM_VIEW_H

#include <stdbool.h>
#include <wayland-server.h>
#include <wlr/types/wlr_xdg_shell.h>
#include <wlr/types/wlr_xdg_decoration_v1.h>
#include <wlr/util/box.h>

#include "wm_content.h"
#include "wm_foreign_toplevel.h"

struct wm_seat;
struct wm_view_vtable;
struct wlr_scene_tree;

typedef void (*wm_surface_iterator_func_t)(struct wlr_surface *surface,
	int sx, int sy, bool constrained, void *data);

struct wm_view {
    struct wm_content super;

    struct wm_view_vtable* vtable;
    uint64_t id; // Unique, never reused
    void* data; // Of the frontend
    bool mapped;
    bool inhibiting_idle;

    bool accepts_input;
    bool blurred; // Behind all of it by the frontend, no matter what the client asks for

    /* defaults to false; if by means of wlr_server_decoration or wlr_toplevel_decoration we know the view is decorated: true */
    bool shows_csd;

    /* Server-side determined states - stored from setter */
    bool floating;
    bool focused;
    bool fullscreen;
    bool maximized;
    bool resizing;
    bool in_sight; // On any output, as of wm_output_find_in_sight
    bool suspended;
    double awake_until_msec; // See wm_view_wake
    double changed_msec, looked_at_msec; // What it shows, and by wm_remote while it is out of sight

    /* See wm_view_track_surfaces */
    struct wl_array surfaces; // struct wm_view_surface
    struct wl_array surfaces_changed; // struct wm_view_surface
    struct wl_array surfaces_next; // Memory reused by wm_view_track_surfaces

    /* While mapped, see wm_foreign_toplevel */
    struct wm_foreign_toplevel* foreign_toplevel;

    /*
     * What the view looked like before its client resized it. While it is animated it is displayed scaled, blending into the
     * new contents hides the sudden change of scale. See wm_view_before_commit
     */
    struct {
        struct wlr_texture* texture; // Possibly NULL
        double started_msec;
    } snapshot;
};

void wm_view_base_init(struct wm_view* view, struct wm_server* server);

/*
 * The damage of a wlr_surface only covers its new contents. In addition, we need to repaint
 * wherever a surface has been moved, resized or restacked since the last call - to be called
 * prior to damaging the view.
 */
void wm_view_track_surfaces(struct wm_view* view);

/*
 * To be called when the client has committed a new state of the main surface, but before it is applied. width and height
 * are the current size of the view (without e.g. client-side shadows, whose size is the offset)
 */
void wm_view_before_commit(struct wm_view* view, struct wlr_surface* surface, int offset_x, int offset_y, int width, int height);

/* Its size possibly does not change along with it, so nothing else would tell the frontend */
void wm_view_mapping_changed(struct wm_view* view);

void wm_view_set_inhibiting_idle(struct wm_view* view, bool inhibiting_idle);
bool wm_view_is_inhibiting_idle(struct wm_view* view);

bool wm_content_is_view(struct wm_content* content);
/* Whether there is anything of it on the output. If the topmost surface is all there is to see, i.e. covers it pixel by pixel, it is returned as well */
bool wm_view_is_visible(struct wm_view* view, struct wm_output* output, struct wlr_surface** covering);
/* seen: What is not hidden by others, in pixels of the output */
bool wm_view_is_uncovered(struct wm_view* view, struct wm_output* output, pixman_region32_t* seen);

/* Those which are out of sight for a while are told so. Returns if there are some to be looked at later */
bool wm_view_suspend_hidden(struct wm_server* server);
bool wm_view_is_in_sight(struct wm_view* view);
/* Lets it draw for a moment anyway, e.g. for a picture */
void wm_view_wake(struct wm_view* view);
bool wm_view_shows_csd(struct wm_view* view);

struct wm_view_vtable {
    void (*destroy)(struct wm_view* view);

    struct wlr_surface* (*surface_at)(struct wm_view* view, double at_x, double at_y, double* sx, double* sy);
    void (*for_each_surface)(struct wm_view* view, wm_surface_iterator_func_t iterator, void* user_data);
    void (*set_activated)(struct wm_view* view, bool activated);

    void (*get_credentials)(struct wm_view* view, pid_t* pid, uid_t* uid, gid_t* gid);
    void (*get_info)(struct wm_view* view, const char** title, const char** app_id, const char** role);
    void (*get_size)(struct wm_view* view, int* width, int* height);
    void (*get_offset)(struct wm_view* view, int* offset_x, int* offset_y);
    void (*get_size_constraints)(struct wm_view* view, int** constraints, int* n_constraints);
    struct wm_view* (*get_parent)(struct wm_view* view);

    void (*request_size)(struct wm_view* view, int width, int height);
    void (*set_floating)(struct wm_view* view, bool floating);
    void (*set_resizing)(struct wm_view* view, bool resizing);
    void (*set_fullscreen)(struct wm_view* view, bool fullscreen);
    void (*set_maximized)(struct wm_view* view, bool maximized);
    void (*focus)(struct wm_view* view, struct wm_seat* seat);
    void (*request_close)(struct wm_view* view);
    void (*set_suspended)(struct wm_view* view, bool suspended); // Optional

    /* Only needed by those which are announced as toplevel, returns false on failure */
    bool (*add_to_scene)(struct wm_view* view, struct wlr_scene_tree* tree);

    void (*structure_printf)(FILE* file, struct wm_view* view);
};

static inline void wm_view_get_credentials(struct wm_view* view, pid_t* pid, uid_t* uid, gid_t* gid){
    (*view->vtable->get_credentials)(view, pid, uid, gid);
}

static inline void wm_view_get_info(struct wm_view* view, const char** title, const char** app_id, const char** role){
    (*view->vtable->get_info)(view, title, app_id, role);
}

static inline void wm_view_request_size(struct wm_view* view, int width, int height){
    (*view->vtable->request_size)(view, width, height);
}

static inline void wm_view_get_size_constraints(struct wm_view* view, int** constraints, int* n_constraints){
    (*view->vtable->get_size_constraints)(view, constraints, n_constraints);
}

static inline void wm_view_get_size(struct wm_view* view, int* width, int* height){
    (*view->vtable->get_size)(view, width, height);
}

static inline void wm_view_get_offset(struct wm_view* view, int* offset_x, int* offset_y){
    (*view->vtable->get_offset)(view, offset_x, offset_y);
}

static inline void wm_view_focus(struct wm_view* view, struct wm_seat* seat){
    (*view->vtable->focus)(view, seat);
}

static inline void wm_view_set_floating(struct wm_view* view, bool floating){
    view->floating = floating;
    (*view->vtable->set_floating)(view, floating);
}

static inline void wm_view_set_resizing(struct wm_view* view, bool resizing){
    view->resizing = resizing;
    (*view->vtable->set_resizing)(view, resizing);
}

static inline void wm_view_set_fullscreen(struct wm_view* view, bool fullscreen){
    view->fullscreen = fullscreen;
    (*view->vtable->set_fullscreen)(view, fullscreen);
    wm_foreign_toplevel_update_state(view);
}

static inline void wm_view_set_maximized(struct wm_view* view, bool maximized){
    view->maximized = maximized;
    (*view->vtable->set_maximized)(view, maximized);
    wm_foreign_toplevel_update_state(view);
}

static inline void wm_view_set_activated(struct wm_view* view, bool activated){
    view->focused = activated;
    (*view->vtable->set_activated)(view, activated);
    wm_foreign_toplevel_update_state(view);
}

static inline bool wm_view_is_floating(struct wm_view* view){
    return view->floating;
}

static inline bool wm_view_is_focused(struct wm_view* view){
    return view->focused;
}

static inline bool wm_view_is_fullscreen(struct wm_view* view){
    return view->fullscreen;
}

static inline bool wm_view_is_maximized(struct wm_view* view){
    return view->maximized;
}

static inline bool wm_view_is_resizing(struct wm_view* view){
    return view->resizing;
}

static inline void wm_view_request_close(struct wm_view* view){
    (*view->vtable->request_close)(view);
}

static inline struct wlr_surface* wm_view_surface_at(struct wm_view* view, double at_x, double at_y, double* sx, double* sy){
    return (*view->vtable->surface_at)(view, at_x, at_y, sx, sy);
}

static inline void wm_view_for_each_surface(struct wm_view* view, wm_surface_iterator_func_t iterator, void* user_data){
    (*view->vtable->for_each_surface)(view, iterator, user_data);
}


static inline struct wm_view* wm_view_get_parent(struct wm_view* view){
    return (*view->vtable->get_parent)(view);
}

static inline void wm_view_structure_printf(FILE* file, struct wm_view* view){
    (*view->vtable->structure_printf)(file, view);
}



#endif
