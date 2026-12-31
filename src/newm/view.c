#include <limits.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <wlr/util/log.h>

#include "wm/wm.h"
#include "wm/wm_output.h"
#include "wm/wm_seat.h"
#include "wm/wm_server.h"
#include "wm/wm_view.h"
#include "wm/wm_view_xdg.h"
#ifdef WM_HAS_XWAYLAND
#include "wm/wm_view_xwayland.h"
#endif

#include "layout.h"
#include "minmax.h"

/*
 * Seconds to wait for a client to accept the size it is asked for. Some never respond before they are mapped
 */
#define RESIZE_PATIENCE .3
#define STACK_OFFSET .05 // Tiles
#define MAX_DEPTH 16
#define NO_MASK 100000.

/*
 * Information
 */
struct newm_view* newm_view_find(struct newm_layout* layout, uint64_t id){
    if(!id || !layout->views_size) return NULL;
    for(size_t slot = id & (layout->views_size - 1); layout->views_by_id[slot]; slot = (slot + 1) & (layout->views_size - 1)){
        if(layout->views_by_id[slot]->id == id) return layout->views_by_id[slot];
    }
    return NULL;
}

/* Ids are consecutive, hardly any collisions */
static void index_views(struct newm_layout* layout){
    size_t size = 16;
    while(size < 2 * (layout->n_views + 1)) size *= 2;
    free(layout->views_by_id);
    layout->views_by_id = calloc(size, sizeof(struct newm_view*));
    if(!layout->views_by_id) abort();
    layout->views_size = size;

    struct newm_view* view;
    wl_list_for_each(view, &layout->views, link){
        size_t slot = view->id & (size - 1);
        while(layout->views_by_id[slot]) slot = (slot + 1) & (size - 1);
        layout->views_by_id[slot] = view;
    }
}

/* view->up is updated one view after the other, while the focus moves on none of them has it */
struct newm_view* newm_view_find_focus(struct newm_layout* layout){
    struct newm_view* view = newm_view_find(layout, layout->pending_focus);
    if(view) return view;
    view = newm_view_focused(layout);
    /* A launcher has the keyboard, but it is not what its commands are about */
    return view && newm_view_is_layer(view) ? newm_view_find(layout, layout->last_window) : view;
}

struct newm_view* newm_view_focused(struct newm_layout* layout){
    const struct wm_view* focused = get_wm()->server->wm_seat->focused_view;
    return focused ? newm_view_find(layout, focused->id) : NULL;
}

static void get_info(const struct newm_view* view, const char** title, const char** app_id, const char** role){
    wm_view_get_info(view->wm_view, title, app_id, role);
}

const char* newm_view_title(const struct newm_view* view){
    const char* title, *app_id, *role;
    get_info(view, &title, &app_id, &role);
    return title ? title : "";
}

const char* newm_view_app_id(const struct newm_view* view){
    const char* title, *app_id, *role;
    get_info(view, &title, &app_id, &role);
    return app_id ? app_id : "";
}

static const char* get_role(const struct newm_view* view){
    const char* title, *app_id, *role;
    get_info(view, &title, &app_id, &role);
    return role ? role : "";
}

pid_t newm_view_pid(const struct newm_view* view){
    pid_t pid;
    uid_t uid;
    gid_t gid;
    wm_view_get_credentials(view->wm_view, &pid, &uid, &gid);
    return pid;
}

bool newm_view_is_layer(const struct newm_view* view){
    return view->initial_kind == NEWM_KIND_LAYER;
}

bool newm_view_is_tiled(const struct newm_view* view, const struct newm_state* state){
    const struct newm_view_state* s = view->panel == NEWM_PANEL_NONE ? newm_state_view(state, view->id) : NULL;
    return s && s->is_tiled;
}

bool newm_view_is_float(const struct newm_view* view, const struct newm_state* state){
    const struct newm_view_state* s = view->panel == NEWM_PANEL_NONE ? newm_state_view(state, view->id) : NULL;
    return s && !s->is_tiled && !s->is_layer && !newm_view_is_pinned(view, state);
}

bool newm_view_is_pinned(const struct newm_view* view, const struct newm_state* state){
    const struct newm_view_state* s = newm_state_view(state, view->id);
    return s && newm_state_workspace(state, s->ws)->pinned == view->id;
}

/* Without decorations of their own, windows are masked and get rounded corners. An offset is most likely a shadow drawn by the client */
bool newm_view_needs_ssd(const struct newm_view* view){
    return !view->up.shows_csd && !view->up.offset_x && !view->up.offset_y && strcmp(newm_view_app_id(view), "catapult");
}

static int depth(const struct newm_view* view){
    int depth = 0;
    for(view = view->parent; view && depth < MAX_DEPTH; view = view->parent) depth++;
    return depth;
}

static bool is_bar(const struct newm_view* view){
    return view->panel == NEWM_PANEL_BAR || view->panel == NEWM_PANEL_TOP_BAR || view->panel == NEWM_PANEL_BOTTOM_BAR;
}

#define NAME(constant, name) #name,
static const char* const panel_names[] = { NEWM_PANELS(NAME) };
#undef NAME

static void load_rules(struct newm_view* view){
    view->rules.floating = -1;
    view->rules.has_size = view->rules.has_pos = false;
    view->rules.opacity = 1.;
    view->rules.shadow = true;
    view->rules.blur_radius = view->rules.blur_passes = 0;
    if(!conf.view_rules) return;

#ifdef WM_HAS_XWAYLAND
    bool xwayland = wm_view_is_xwayland(view->wm_view);
#else
    bool xwayland = false;
#endif
    struct newm_value* description = newm_table();
    newm_table_set(description, "id", newm_number(view->id));
    newm_table_set(description, "app_id", newm_string(newm_view_app_id(view)));
    newm_table_set(description, "title", newm_string(newm_view_title(view)));
    newm_table_set(description, "role", newm_string(get_role(view)));
    newm_table_set(description, "pid", newm_number(newm_view_pid(view)));
    newm_table_set(description, "is_xwayland", newm_bool(xwayland));
    newm_table_set(description, "is_floating", newm_bool(view->up.floating));
    newm_table_set(description, "panel", newm_string(view->panel == NEWM_PANEL_NONE ? NULL : panel_names[view->panel]));
    newm_table_set(description, "parent", view->parent ? newm_number(view->parent->id) : NULL);
    struct newm_value* rules = newm_call(conf.view_rules, 1, &description);
    newm_unref(description);

    const struct newm_value* value;
    if((value = newm_get(rules, "float"))) view->rules.floating = newm_to_bool(value, false);
    if((value = newm_get(rules, "float_size"))){
        view->rules.has_size = true;
        view->rules.w = newm_to_number(newm_at(value, 0), 0.);
        view->rules.h = newm_to_number(newm_at(value, 1), 0.);
    }
    if((value = newm_get(rules, "float_pos"))){
        view->rules.has_pos = true;
        view->rules.x = newm_to_number(newm_at(value, 0), 0.);
        view->rules.y = newm_to_number(newm_at(value, 1), 0.);
    }
    view->rules.opacity = newm_to_number(newm_get(rules, "opacity"), 1.);
    view->rules.shadow = newm_to_bool(newm_get(rules, "shadow"), true);
    value = newm_get(rules, "blur");
    view->rules.blur_radius = newm_to_number(newm_get(value, "radius"), 0.);
    view->rules.blur_passes = newm_to_number(newm_get(value, "passes"), 0.);
    newm_unref(rules);
}

static bool decide_floating(const struct newm_view* view){
    if(view->parent) return true;
    const int* c = view->up.constraints;
    if(view->up.n_constraints >= 4 && c[0] > 0 && c[2] > 0 && c[0] == c[1] && c[2] == c[3]) return true;
    return view->rules.floating >= 0 ? view->rules.floating : view->up.floating;
}

/*
 * How it is displayed, by kind
 */
static struct newm_down reduce_panel(const struct newm_view* view, const struct newm_state* state, const struct newm_workspace* ws){
    struct newm_down down = newm_down_default;
    down.opacity = view->rules.opacity;
    double w = 0., h = 0., perc = 0.;
    if(view->panel == NEWM_PANEL_LAUNCHER){
        down.z_index = 1000.;
        down.corner_radius = conf.launcher_corner_radius;
        w = conf.launcher_w;
        h = conf.launcher_h;
        perc = state->launcher_perc;
    }else if(view->panel == NEWM_PANEL_LOCK){
        down.z_index = 10000.;
        down.corner_radius = conf.lock_corner_radius;
        down.lock_enabled = true;
        w = conf.lock_w;
        h = conf.lock_h;
        perc = state->lock_perc;
    }else{
        return down;
    }
    down.accepts_input = true;
    down.width = rint(ws->width * w);
    down.height = rint(ws->height * h);
    down.box = (struct newm_box){
        ws->x + (ws->width - down.width) / 2., ws->y + (ws->height - down.height) / 2. + (1. - perc) * ws->height, down.width, down.height
    };
    down.logical_box = down.box;
    return down;
}

enum { ANCHOR_TOP = 1, ANCHOR_BOTTOM = 2, ANCHOR_LEFT = 4, ANCHOR_RIGHT = 8 };

static double place_between(double start, double extent, double size, bool at_start, bool at_end, double margin_start, double margin_end){
    if(at_end && !at_start) return start + extent - margin_end - size;
    if(at_start && !at_end) return start + margin_start;
    return start + floor((extent - size) / 2.);
}

/* Size to be requested in width and height */
static struct newm_box place_layer(const struct newm_output* output, const struct newm_up* up, bool use_size, int* width, int* height){
    /* See wm_view_layer: anchor, width, height, exclusive zone, layer, margin (left, top, right, bottom), keyboard interactivity */
    const int* c = up->constraints, *margin = &up->constraints[5];
    int w = *width = c[1] ? c[1] : output->width - margin[0] - margin[2];
    int h = *height = c[2] ? c[2] : output->height - margin[1] - margin[3];
    if(use_size && up->width > 0 && up->height > 0){
        w = up->width;
        h = up->height;
    }
    return (struct newm_box){
        place_between(output->x, output->width, w, c[0] & ANCHOR_LEFT, c[0] & ANCHOR_RIGHT, margin[0], margin[2]),
        place_between(output->y, output->height, h, c[0] & ANCHOR_TOP, c[0] & ANCHOR_BOTTOM, margin[1], margin[3]),
        w, h
    };
}

static struct newm_down reduce_layer(const struct newm_view* view, const struct newm_state* state, const struct newm_view_state* s, const struct newm_ws_state* ws_state){
    struct newm_down down = newm_down_default;
    down.floating = 1;
    down.accepts_input = true;

    static const double z_index[] = { -2000., -1000., 1000., 2000. };
    int layer = view->up.constraints[4];
    if(layer >= 0 && layer < 4) down.z_index = z_index[layer];
    /* Allows the lock panel to cover all outputs */
    if(view->panel == NEWM_PANEL_LOCK){
        down.z_index = 9000.;
        down.lock_enabled = true;
    }
    if(view->up.focused) down.z_index += 1.;

    const struct newm_output* output = newm_layout_output(view->layout, view->up.fixed_output);
    if(!output && view->layout->n_outputs) output = &view->layout->outputs[0];
    if(!output) return down;
    down.fixed_output = output->key;
    down.box = place_layer(output, &view->up, true, &down.width, &down.height);

    if(is_bar(view)){
        bool top = view->panel == NEWM_PANEL_TOP_BAR || (view->panel == NEWM_PANEL_BAR && down.box.y - output->y < 1.);
        if(top) down.box.y -= down.box.h * 1.2 * (1. - ws_state->top_bar_dy);
        else down.box.y += down.box.h * 1.2 * (1. - ws_state->bottom_bar_dy);
    }
    if(s->layer_initial) down.box = (struct newm_box){ down.box.x + down.box.w / 2., down.box.y + down.box.h / 2., 0., 0. };

    /* Popups of a bar are larger than itself */
    down.mask = (struct newm_box){ -NO_MASK, -NO_MASK, down.width + 2. * NO_MASK, down.height + 2. * NO_MASK };
    down.logical_box = down.box;
    down.opacity = view->rules.opacity * (down.lock_enabled && !state->final ? 1. : state->background_opacity);
    return down;
}

static struct newm_box swallowed(struct newm_box box){
    return (struct newm_box){ box.x + box.w / 2., box.y + box.h / 2., 0., 0. };
}

static struct newm_down reduce_floating(const struct newm_view* view, const struct newm_state* state, const struct newm_view_state* s,
        const struct newm_workspace* ws, const struct newm_ws_state* ws_state){
    struct newm_down down = newm_down_default;
    down.floating = 1;
    down.accepts_input = !s->hidden;
    down.z_index = depth(view) + 2. + view->up.focused;
    if(s->float_w > 0.){
        down.width = s->float_w;
        down.height = s->float_h;
    }

    bool hidden = s->float_w == 0. && s->float_h == 0.;
    struct newm_columns columns = newm_state_columns(ws_state, ws_state->size);
    double zoom = (ws_state->size_origin ? ws_state->size_origin : ws_state->size) / ws_state->size;
    double w = hidden ? 0. : rint(view->up.width * zoom), h = hidden ? 0. : rint(view->up.height * zoom);
    down.box = (struct newm_box){
        ws->x + (columns.left + s->float_i - ws_state->i) * ws->width / columns.total, ws->y + (s->float_j - ws_state->j) * ws->height / ws_state->size, w, h
    };

    if(newm_view_needs_ssd(view)){
        down.corner_radius = conf.view_corner_radius / max(1., ws_state->size / 2.);
        down.mask = (struct newm_box){ 0., 0., w, h };
    }else{
        down.mask = (struct newm_box){ -ws->width, -ws->height, w + 2. * ws->width, h + 2. * ws->height };
    }

    down.opacity = view->rules.opacity * state->background_opacity;
    down.logical_box = (struct newm_box){ down.box.x + view->up.offset_x * zoom, down.box.y + view->up.offset_y * zoom, w, h };
    if(s->hidden){
        down.box.x = ws->x + s->float_i * ws->width;
        down.box.y = ws->y + s->float_j * ws->height;
        down.opacity = 0.;
    }
    /* Nothing of it is drawn, hence the client does not draw anything either */
    if(s->swallowed || s->hidden) down.box = down.logical_box = swallowed(down.box);
    return down;
}

static double tiles_height(const struct newm_workspace* ws, const struct newm_ws_state* ws_state){
    return ws->height - ws_state->top_excluded - ws_state->bottom_excluded;
}

static struct newm_down reduce_tiled(const struct newm_view* view, const struct newm_state* state, const struct newm_view_state* s,
        const struct newm_workspace* ws, const struct newm_ws_state* ws_state, bool ignore_min_size){
    struct newm_down down = newm_down_default;
    down.floating = 0;
    down.accepts_input = true;
    down.z_index = depth(view) + view->up.focused;
    down.is_fullscreen = ws_state->fullscreen;

    double height = tiles_height(ws, ws_state), zoom_out = max(1., ws_state->size / 2.);
    double padding = ws_state->fullscreen ? conf.view_fullscreen_padding : conf.view_padding;
    double scaled_padding = padding / zoom_out;
    if(!ws_state->fullscreen || conf.view_fullscreen_padding != 0.) down.corner_radius = conf.view_corner_radius / zoom_out;

    struct newm_columns columns = newm_state_columns(ws_state, ws_state->size);
    double column = ws->width / columns.total, row = height / ws_state->size;
    double i = s->i, j = s->j, w = s->w, h = s->h;
    double w_requested = s->scaling ? s->scale_w : s->w, h_requested = s->scaling ? s->scale_h : s->h;
    if(!ws_state->fullscreen && s->stack_len > 1){
        double at = s->stack_pos / (s->stack_len - 1.), offset_j = STACK_OFFSET * column / row;
        i += STACK_OFFSET * at;
        j += offset_j * at;
        w -= STACK_OFFSET;
        h -= offset_j;
        w_requested -= STACK_OFFSET;
        h_requested -= offset_j;
    }

    double x = (columns.left + i - ws_state->i) * column;
    double y = (j - ws_state->j) * row + ws_state->top_excluded;
    w *= column;
    h *= row;
    if(w != 0. && h != 0.){
        x += scaled_padding;
        y += scaled_padding;
        w -= 2. * scaled_padding;
        h -= 2. * scaled_padding;
    }

    double size = ws_state->size_origin ? ws_state->size_origin : ws_state->size;
    double requested_padding = ws_state->size_origin ? padding / max(1., size / 2.) : scaled_padding;
    int width = rint(w_requested * ws->width / newm_state_columns(ws_state, size).total - 2. * requested_padding);
    int height_requested = rint(h_requested * height / size - 2. * requested_padding);

    /* The client is not able to have this size, keep the aspect ratio instead */
    if(!ignore_min_size && view->up.n_constraints >= 4){
        const int* c = view->up.constraints;
        double before = width > 0 ? height_requested / (double)width : 1.;
        if(c[0] > 0 && width < c[0]) width = c[0];
        if(c[1] > 0 && width > c[1]) width = c[1];
        if(c[2] > 0 && height_requested < c[2]) height_requested = c[2];
        if(c[3] > 0 && height_requested > c[3]) height_requested = c[3];
        double after = width > 0 ? height_requested / (double)width : 1.;
        if(before > 0. && after > 0. && fabs(before - after) > .001){
            if(after < before) h *= after / before;
            else w *= before / after;
        }
    }
    down.width = width;
    down.height = height_requested;

    down.logical_box = (struct newm_box){ x + ws->x, y + ws->y, w, h };
    down.box = down.logical_box;
    down.mask = (struct newm_box){ 0., 0., w, h };
    /* Some draw shadows although being asked not to, cut them off */
    if(view->up.width > 0 && view->up.height > 0){
        down.mask.x = view->up.offset_x / (double)view->up.width * w;
        down.mask.y = view->up.offset_y / (double)view->up.height * h;
        down.box.x -= down.mask.x;
        down.box.y -= down.mask.y;
    }
    down.opacity = view->rules.opacity * state->background_opacity;

    if(view->block && s->is_tiled && !ws_state->fullscreen){
        double scale = 1. - (1. - conf.blocks_window_scale) * newm_blocks_far(ws_state);
        double cx = down.logical_box.x + w / 2., cy = down.logical_box.y + h / 2.;
        down.logical_box = (struct newm_box){ cx - w / 2. * scale, cy - h / 2. * scale, w * scale, h * scale };
        down.box = (struct newm_box){ cx + (down.box.x - cx) * scale, cy + (down.box.y - cy) * scale, w * scale, h * scale };
        down.mask = (struct newm_box){ down.mask.x * scale, down.mask.y * scale, w * scale, h * scale };
        down.corner_radius *= scale;
    }

    if(s->swallowed){
        down.mask = (struct newm_box){ 0 };
        down.box = down.logical_box = swallowed(down.box);
    }

    /* While being moved it belongs to all of them */
    if(!s->moving || s->scaling){
        down.has_workspace = true;
        down.workspace = newm_tiles_area(ws, ws_state);
    }
    return down;
}

struct newm_box newm_tiles_area(const struct newm_workspace* ws, const struct newm_ws_state* ws_state){
    struct newm_columns columns = newm_state_columns(ws_state, ws_state->size);
    double column = ws->width / columns.total;
    return (struct newm_box){ ws->x + columns.left * column, ws->y, columns.free * column, ws->height };
}

/* As high as the screen, on top of the tiles */
static struct newm_down reduce_pinned(const struct newm_view* view, const struct newm_state* state, const struct newm_view_state* s,
        const struct newm_workspace* ws, const struct newm_ws_state* ws_state){
    struct newm_view_state at = *s;
    at.h = ws_state->size_origin ? min(ws_state->size_origin, ws_state->size) : ws_state->size;
    at.w = ws_state->pinned_w;
    at.i = ws_state->pinned_right ? ws_state->i + newm_state_columns(ws_state, ws_state->size).free : ws_state->i - at.w;
    at.j = ws_state->j + (ws_state->size - at.h) / 2.;
    struct newm_down down = reduce_tiled(view, state, &at, ws, ws_state, false);
    down.has_workspace = false; // Not affected by the camera
    down.z_index += 1.5;

    if(ws_state->fullscreen){
        down.opacity = 0.;
        down.mask = (struct newm_box){ 0 };
        down.box = down.logical_box = swallowed(down.box);
        down.width = down.height = -1;
    }
    return down;
}

void newm_view_reduce(struct newm_view* view, const struct newm_state* state, struct newm_down* down){
    const struct newm_view_state* s = newm_state_view(state, view->id);
    const struct newm_workspace* ws = s ? newm_layout_workspace(view->layout, s->ws) : NULL;
    const struct newm_ws_state* ws_state = s ? newm_state_workspace(state, s->ws) : NULL;
    if(!ws || !ws_state){
        /* Its first appearance is still to come */
        *down = view->has_initial ? view->initial : newm_down_default;
        return;
    }
    if(view->panel != NEWM_PANEL_NONE && !newm_view_is_layer(view)) *down = reduce_panel(view, state, ws);
    else if(s->is_tiled) *down = reduce_tiled(view, state, s, ws, ws_state, false);
    else if(s->is_layer) *down = reduce_layer(view, state, s, ws_state);
    else if(ws_state->pinned == view->id) *down = reduce_pinned(view, state, s, ws, ws_state);
    else *down = reduce_floating(view, state, s, ws, ws_state);
}

/*
 * Before it is shown
 */
static struct newm_workspace* find_workspace(struct newm_view* view){
    const struct newm_output* output = newm_layout_output(view->layout, view->up.fixed_output);
    struct newm_workspace* ws = output ? newm_layout_workspace_at(view->layout, output->x, output->y) : NULL;
    return ws ? ws : newm_layout_active_workspace(view->layout);
}

static struct newm_down init_layer(struct newm_view* view, const struct newm_workspace* ws){
    struct newm_down down = newm_down_default;
    const struct newm_output* output = newm_layout_output(view->layout, view->up.fixed_output);
    for(size_t i=0; !output && i<view->layout->n_outputs; i++){
        if(newm_layout_workspace_at(view->layout, view->layout->outputs[i].x, view->layout->outputs[i].y) == ws) output = &view->layout->outputs[i];
    }
    if(!output) return down;
    down.fixed_output = output->key;
    place_layer(output, &view->up, false, &down.width, &down.height);
    return down;
}

static struct newm_down init_floating(const struct newm_view* view, const struct newm_workspace* ws){
    struct newm_down down = newm_down_default;
    const int* c = view->up.constraints;
    bool constrained = view->up.n_constraints >= 4;
    double width = view->up.width, height = view->up.height;
    if(view->rules.has_size){
        width = view->rules.w > 1. ? view->rules.w : rint(view->rules.w * ws->width);
        height = view->rules.h > 1. ? view->rules.h : rint(view->rules.h * ws->height);
    }else if(conf.view_floating_min_size && constrained && c[0] > 0 && c[2] > 0){
        width = c[0];
        height = c[2];
    }
    if(constrained){
        width = max(c[0], c[1] > 0 ? min(c[1], width) : width);
        height = max(c[2], c[3] > 0 ? min(c[3], height) : height);
    }
    down.floating = 1;
    down.width = width;
    down.height = height;
    return down;
}

/* A guess, it is not known for sure whether it is going to be tiled: Clients change their constraints later on */
static struct newm_down init_tiled(struct newm_view* view, const struct newm_workspace* ws){
    const struct newm_state* state = view->layout->state;
    const struct newm_ws_state* ws_state = newm_state_workspace(state, ws->handle);
    bool constrained = view->up.n_constraints >= 4;
    struct newm_view_state s = { .is_tiled = true, .w = 1., .h = 1. };
    struct newm_down down;
    for(int attempt=0; attempt<3; attempt++){
        down = reduce_tiled(view, state, &s, ws, ws_state, true);
        if(constrained && down.width < view->up.constraints[0]) s.w += 1.;
        if(constrained && down.height < view->up.constraints[2]) s.h += 1.;
    }
    down.box = down.logical_box = (struct newm_box){ 0 };
    return down;
}

static void init(struct newm_view* view){
    if(!view->has_initial) load_rules(view);
    const struct newm_workspace* ws = find_workspace(view);
    bool is_layer = !strcmp(get_role(view), "layer");

    view->panel = newm_panels_find(newm_view_pid(view));
    /* A desktop shell has more than just the bar */
    if(view->panel == NEWM_PANEL_BAR && is_layer && conf.bar_namespace && strcmp(newm_view_app_id(view), conf.bar_namespace)) view->panel = NEWM_PANEL_NONE;

    if(is_layer){
        view->initial_kind = NEWM_KIND_LAYER;
        view->initial = init_layer(view, ws);
    }else if(view->panel != NEWM_PANEL_NONE){
        view->initial_kind = NEWM_KIND_PANEL;
        view->initial = newm_down_default;
        /* Focus is refused while locked unless this is known beforehand */
        view->initial.lock_enabled = view->panel == NEWM_PANEL_LOCK;
    }else if(decide_floating(view)){
        view->initial_kind = NEWM_KIND_FLOATING;
        view->initial = init_floating(view, ws);
    }else{
        view->initial_kind = NEWM_KIND_TILED;
        view->initial = init_tiled(view, ws);
    }
    view->has_initial = true;
    view->damaged = true;
}

/*
 * First appearance
 */
static struct newm_state* leave_overview(const struct newm_state* state, int ws){
    struct newm_state* copy = newm_state_copy(state);
    if(newm_state_all_in_overview(state)) newm_state_set_overview_all(copy, false, 0);
    else newm_state_set_overview(copy, ws, false, 0);
    return copy;
}

struct interval { int from, to; };

static int compare_intervals(const void* a, const void* b){
    const struct interval* x = a, *y = b;
    return (x->from > y->from) - (x->from < y->from);
}

/* First free tile in this row, not to the left of i */
static int find_free_in_row(const struct newm_state* state, int ws, int i, int j){
    struct interval* used = malloc((state->n_views + 1) * sizeof(struct interval));
    if(!used) abort();
    size_t n = 0;
    for(size_t v=0; v<state->n_views; v++){
        const struct newm_view_state* s = &state->views[v];
        if(s->ws != ws || !s->is_tiled || s->swallowed || floor(s->j) > j || ceil(s->j + s->h - 1.) < j) continue;
        used[n++] = (struct interval){ floor(s->i), ceil(s->i + s->w - 1.) };
    }
    qsort(used, n, sizeof(struct interval), compare_intervals);
    for(size_t v=0; v<n && used[v].from <= i; v++) if(used[v].to >= i) i = used[v].to + 1;
    free(used);
    return i;
}

/* Visible tiles are marked once, instead of comparing each of them to each window */
static bool find_visible_place(const struct newm_state* state, const struct newm_ws_state* ws, int w, int h, int* place_i, int* place_j){
    int i0 = floor(ws->i), j0 = floor(ws->j), cols = ceil(ws->i + newm_state_columns(ws, ws->size).free) - i0, rows = ceil(ws->j + ws->size) - j0;
    int width = cols + w, height = rows + h;
    bool* used = calloc((size_t)width * height, sizeof(bool));
    if(!used) abort();
    for(size_t v=0; v<state->n_views; v++){
        const struct newm_view_state* s = &state->views[v];
        if(s->ws != ws->handle || !s->is_tiled || s->swallowed) continue;
        int to_i = min(ceil(s->i + s->w - 1.) - i0, width - 1), to_j = min(ceil(s->j + s->h - 1.) - j0, height - 1);
        for(int j=max(floor(s->j) - j0, 0.); j<=to_j; j++){
            for(int i=max(floor(s->i) - i0, 0.); i<=to_i; i++) used[j * width + i] = true;
        }
    }

    int* sums = newm_tiles_sum(used, width, height);
    free(used);

    bool found = false;
    for(int j=0; j<rows && !found; j++){
        for(int i=0; i<cols && !found; i++){
            found = newm_tiles_free(sums, width, height, i, j, w, h);
            *place_i = i0 + i;
            *place_j = j0 + j;
        }
    }
    free(sums);
    return found;
}

static void place_initial(struct newm_layout* layout, const struct newm_state* state, int ws, int w, int h, int* i, int* j){
    const struct newm_ws_state* ws_state = newm_state_workspace(state, ws);
    bool empty = true;
    for(size_t v=0; v<state->n_views && empty; v++) empty = state->views[v].ws != ws || !state->views[v].is_tiled;
    *i = *j = 0;
    if(empty) return;

    struct newm_extent extent = newm_state_extent(state, ws);
    int min_i = floor(extent.min_i), min_j = floor(extent.min_j), max_i = floor(extent.max_i), max_j = floor(extent.max_j);
    int visible_i = floor(ws_state->i), visible_j = floor(ws_state->j);
    if(ceil(ws_state->i + newm_state_columns(ws_state, ws_state->size).free - 1.) - visible_i > max_i - min_i){
        *i = max_i + 1;
        *j = min_j > visible_j ? min_j : visible_j;
    }else if(ceil(ws_state->j + ws_state->size - 1.) - visible_j > max_j - min_j){
        *i = min_i > visible_i ? min_i : visible_i;
        *j = max_j + 1;
    }else if(!find_visible_place(state, ws_state, w, h, i, j)){
        /* To the right of the focused one, or of what is visible */
        const struct newm_view* focused = newm_view_focused(layout);
        const struct newm_view_state* s = focused ? newm_state_view(state, focused->id) : NULL;
        if(s && (s->ws != ws || !s->is_tiled)) s = NULL;
        *j = s ? rint(s->j) : visible_j;
        *i = find_free_in_row(state, ws, s ? rint(s->i + s->w) : (int)ceil(ws_state->i + newm_state_columns(ws_state, ws_state->size).free), *j);
    }
}

void newm_view_show_tiled(struct newm_view* view, struct newm_workspace* ws, const struct newm_state* state, const struct newm_view_state* before,
        struct newm_state** initial, struct newm_state** final){
    const struct newm_ws_state* ws_state = newm_state_workspace(state, ws->handle);
    double size = ws_state->size_origin ? ws_state->size_origin : ws_state->size;
    bool constrained = view->up.n_constraints >= 4;
    int w = constrained ? max(1., ceil(view->up.constraints[0] * newm_state_columns(ws_state, size).total / ws->width)) : 1;
    int h = constrained ? max(1., ceil(view->up.constraints[2] * size / tiles_height(ws, ws_state))) : 1;
    if(before){
        w = max(w, before->w);
        h = max(h, before->h);
    }

    /* Only what is new ends an overview */
    struct newm_state* to = before ? newm_state_copy(state) : leave_overview(state, ws->handle);
    bool overview = newm_state_suspend_overview(to, ws->handle);
    int i, j;
    newm_blocks_join(view);
    if(!newm_blocks_place(view, to, ws->handle, w, h, &i, &j)) place_initial(view->layout, to, ws->handle, w, h, &i, &j);

    struct newm_view_state s = { .id = view->id, .ws = ws->handle, .is_tiled = true, .i = i, .j = j, .w = w, .h = h, .stack_len = 1, .stack_idx = view->id };
    newm_state_set_view(to, &s);
    newm_view_focus(view);
    newm_blocks_make_room(view->layout, to, view);
    s = *newm_state_view(to, view->id);
    if(before) newm_state_look_at(to, view->id);
    else newm_state_focus(to, view->id);
    if(overview) newm_state_resume_overview(to, ws->handle);
    if(before) newm_state_settle(to, before->ws);

    /* Grows out of its center */
    struct newm_state* from = newm_state_copy(state);
    s.moving = s.scaling = true;
    s.move_i = s.i;
    s.move_j = s.j;
    s.move_ws = ws->handle;
    s.scale_w = s.w;
    s.scale_h = s.h;
    s.i += s.w / 2.;
    s.j += s.h / 2.;
    s.w = s.h = 0.;
    newm_state_set_view(from, &s);

    newm_focus_update(view->layout, view, to);
    *initial = from;
    *final = to;
}

static void show_floating(struct newm_view* view, struct newm_workspace* ws, const struct newm_state* state, struct newm_state** initial, struct newm_state** final){
    struct newm_state* to = leave_overview(state, ws->handle);
    const struct newm_ws_state* ws_state = newm_state_workspace(to, ws->handle);
    double w = view->initial.width, h = view->initial.height;
    struct newm_columns columns = newm_state_columns(ws_state, ws_state->size);
    double i_scale = columns.total / ws->width, j_scale = ws_state->size / ws->height;

    double ci = ws_state->i - columns.left + columns.total / 2., cj = ws_state->j + ws_state->size / 2.;
    const struct newm_view_state* parent = view->parent ? newm_state_view(to, view->parent->id) : NULL;
    if(view->rules.has_pos){
        ci = ws_state->i - columns.left + view->rules.x * columns.total;
        cj = ws_state->j + view->rules.y * ws_state->size;
    }else if(parent && parent->is_tiled){
        ci = parent->i + parent->w / 2.;
        cj = parent->j + parent->h / 2.;
    }else if(parent){
        ci = parent->float_i + parent->float_w * i_scale / 2.;
        cj = parent->float_j + parent->float_h * j_scale / 2.;
    }

    struct newm_view_state s = { .id = view->id, .ws = ws->handle, .float_i = ci, .float_j = cj, .stack_len = 1, .stack_idx = view->id };
    struct newm_state* from = newm_state_copy(state);
    newm_state_set_view(from, &s);
    s.float_i = ci - w * i_scale / 2.;
    s.float_j = cj - h * j_scale / 2.;
    s.float_w = w;
    s.float_h = h;
    newm_state_set_view(to, &s);

    newm_view_focus(view);
    newm_focus_update(view->layout, view, to);
    *initial = from;
    *final = to;
}

static void show_other(struct newm_view* view, struct newm_workspace* ws, const struct newm_state* state, struct newm_state** initial, struct newm_state** final){
    struct newm_view_state s = { .id = view->id, .ws = ws->handle, .is_layer = true, .stack_len = 1 };
    *initial = newm_state_copy(state);
    newm_state_set_view(*initial, &s);

    if(view->initial_kind == NEWM_KIND_PANEL){
        view->damaged = true;
        /* Restarted while locked - without focus there is no way to unlock */
        if(view->panel == NEWM_PANEL_LOCK && newm_layout_is_locked(view->layout)) newm_view_focus(view);
    }else if(view->panel != NEWM_PANEL_NONE){
        /* The final state makes room for the bar */
        *final = newm_state_copy(*initial);
    }else if(view->up.constraints[9]){
        /* Wants to have the keyboard */
        newm_view_focus(view);
        newm_focus_update(view->layout, view, *initial);
    }
}

static void show(struct newm_layout* layout, struct newm_change* change, struct newm_state** initial, struct newm_state** final){
    struct newm_view* view = newm_view_find(layout, change->view);
    if(!view || view->mapped) return;
    load_rules(view);
    const struct newm_view* focused = newm_view_find_focus(layout);
    view->opened_from = focused ? focused->id : 0;

    struct newm_workspace* ws = find_workspace(view);
    const struct newm_ws_state* s = newm_state_workspace(layout->state, ws->handle);
    const struct newm_view_state* opener = focused ? newm_state_view(layout->state, focused->id) : NULL;
    view->opened_at = (struct newm_viewpoint){ 0 };
    if(opener && opener->ws == ws->handle){
        view->opened_at = (struct newm_viewpoint){ s->i, s->j, s->size };
        if(s->overview) view->opened_at = (struct newm_viewpoint){ s->before_overview.i, s->before_overview.j, s->before_overview.size };
        view->opened_at.i -= opener->i;
        view->opened_at.j -= opener->j;
    }

    if(view->initial_kind == NEWM_KIND_TILED){
        newm_view_show_tiled(view, ws, layout->state, NULL, initial, final);
        view->opened_fullscreen = view->wants_fullscreen && conf.view_accept_fullscreen && !newm_state_workspace(*final, ws->handle)->fullscreen;
        if(view->opened_fullscreen) newm_state_enter_fullscreen(*final, view->id);
    }else if(view->initial_kind == NEWM_KIND_FLOATING) show_floating(view, ws, layout->state, initial, final);
    else show_other(view, ws, layout->state, initial, final);
    view->mapped = true;
    newm_view_validate_decorations(view, view->initial_kind == NEWM_KIND_FLOATING);
    newm_script_tell_view(view, "window_open");
}

/*
 * Exchange with the core
 */
static bool update_up(struct newm_view* view){
    struct wm_view* wm_view = view->wm_view;
    /* Including padding, it is compared as a whole */
    struct newm_up up;
    memset(&up, 0, sizeof(up));
    up.mapped = wm_view->mapped;
    up.floating = wm_view_is_floating(wm_view);
    up.focused = wm_view_is_focused(wm_view);
    up.fullscreen = wm_view_is_fullscreen(wm_view);
    up.maximized = wm_view_is_maximized(wm_view);
    up.resizing = wm_view_is_resizing(wm_view);
    up.shows_csd = wm_view_shows_csd(wm_view);
    wm_view_get_size(wm_view, &up.width, &up.height);
    wm_view_get_offset(wm_view, &up.offset_x, &up.offset_y);

    int* constraints, n;
    wm_view_get_size_constraints(wm_view, &constraints, &n);
    up.n_constraints = n < 10 ? n : 10;
    memcpy(up.constraints, constraints, up.n_constraints * sizeof(int));

    const struct wm_output* output = wm_content_get_output(&wm_view->super);
    up.fixed_output = output ? output->key : -1;

    if(!view->parent){
        struct wm_view* parent = wm_view_get_parent(wm_view);
        if(parent && parent != wm_view) view->parent = parent->data;
    }

    bool changed = !view->has_up || memcmp(&up, &view->up, sizeof(up));
    view->up = up;
    view->has_up = true;
    return changed;
}

static void apply(struct newm_view* view, const struct newm_down* down, bool force_size){
    struct wm_view* wm_view = view->wm_view;
    struct wm_content* content = &wm_view->super;

    wm_content_set_opacity(content, down->opacity);
    wm_content_set_corner_radius(content, down->corner_radius);
    if(down->floating >= 0) wm_view_set_floating(wm_view, down->floating);
    struct newm_box box = newm_round(view->layout, down->box, true);
    wm_content_set_box(content, box.x, box.y, box.w, box.h);
    /* Has to follow, otherwise it might cut off a row of pixels */
    double mask_w = down->box.w > 0. ? box.w / down->box.w : 1., mask_h = down->box.h > 0. ? box.h / down->box.h : 1.;
    struct newm_box mask = newm_snap((struct newm_box){ down->mask.x * mask_w, down->mask.y * mask_h, down->mask.w * mask_w, down->mask.h * mask_h });
    wm_content_set_mask(content, mask.x, mask.y, mask.w, mask.h);
    wm_content_set_z_index(content, down->z_index);
    wm_content_set_lock_enabled(content, down->lock_enabled);
    wm_view->accepts_input = down->accepts_input;
    if(down->has_workspace){
        struct newm_box ws = newm_round(view->layout, down->workspace, true);
        wm_content_set_workspace(content, ws.x, ws.y, ws.w, ws.h);
    }else{
        wm_content_set_workspace(content, 0., 0., -1., -1.);
    }

    /* The output matters for the size */
    if(down->fixed_output != view->up.fixed_output) wm_content_set_output(content, down->fixed_output, NULL);
    bool size_changed = !view->has_down || down->width != view->down.width || down->height != view->down.height;
    if((size_changed || force_size) && down->width > 0 && down->height > 0) wm_view_request_size(wm_view, down->width, down->height);
    view->down = *down;
    view->has_down = true;

    int fullscreen = view->pending_fullscreen;
    /* Behind the lock screen it has to wait */
    bool focus = view->layout->pending_focus == view->id && (down->lock_enabled || !newm_layout_is_locked(view->layout)), close = view->pending_close;
    view->pending_fullscreen = -1;
    if(focus) view->layout->pending_focus = 0;
    view->pending_close = false;
    if(focus){
        wm_focus_view(wm_view);
        newm_layout_request_frame(); // The one which had it before has possibly been updated already
    }
    if(fullscreen >= 0) wm_view_set_fullscreen(wm_view, fullscreen);
    if(close) wm_view_request_close(wm_view);
}

void newm_view_note_workspace(struct newm_view* view, const struct newm_view_state* s){
    struct newm_workspace* ws = newm_layout_workspace(view->layout, s->ws);
    if(!ws) return;
    view->layout->focused_workspace = ws->handle;
    ws->focus_hint = view->id;
    if(!s->is_layer) ws->focus_before_layer = view->id;
}

static void handle_focused(struct newm_view* view){
    struct newm_layout* layout = view->layout;
    const struct newm_view_state* s = newm_state_view(layout->state, view->id);
    if(s) newm_view_note_workspace(view, s);
    if(s && !s->is_layer){
        layout->last_window = view->id;
        view->focused_at = ++layout->focus_counter;
        wl_list_remove(&view->focus_link);
        wl_list_insert(&layout->focus_order, &view->focus_link);
    }
    newm_focus_update(layout, view, NULL);
    newm_script_tell_view(view, "window_focus");
}

static void keep_state(struct newm_layout* layout, struct newm_change* change, struct newm_state** initial, struct newm_state** final){
    *final = newm_state_copy(layout->state);
}

static void handle_resized(struct newm_view* view){
    struct newm_layout* layout = view->layout;
    bool client_leading = !view->has_down || view->up.width != view->down.width || view->up.height != view->down.height;
    struct newm_view_state* s = newm_state_view(layout->state, view->id);
    if(client_leading && view->up.floating && s && !s->scaling && !wm_view_xdg_awaits_size(view->wm_view)){
        s->float_w = view->up.width;
        s->float_h = view->up.height;
    }
    /* Adjust the room made for the bar */
    if(view->mapped && newm_view_is_layer(view) && is_bar(view)) newm_animate(layout, conf.anim_time, keep_state)->overlay_safe = true;
    newm_focus_damage(layout);
}

/*
 * Clients adjust their size and decorations during an animation (e.g. leaving fullscreen brings back the titlebar). This changes where
 * to find the actual window within the surface - do not wait until the end of the animation to take it into account
 */
static void validate_animation(struct newm_view* view){
    const struct newm_change* change = view->layout->change;
    if(!view->anim.active || !change || !change->final) return;
    int geometry[4] = { view->up.offset_x, view->up.offset_y, view->up.width, view->up.height };
    if(!memcmp(geometry, view->anim_geometry, sizeof(geometry))) return;
    memcpy(view->anim_geometry, geometry, sizeof(geometry));

    /* The size of floating windows is the one of the client, changing it now would be a jump */
    const struct newm_state* from = view->layout->state, *to = change->final;
    if(!newm_view_is_tiled(view, from) || !newm_view_is_tiled(view, to)) return;

    struct newm_down current, next;
    newm_view_reduce(view, from, &current);
    newm_view_reduce(view, to, &next);
    struct newm_interpolation interpolation = newm_interpolate_view(view->layout, &current, &next);
    newm_anim_replace(&view->anim, &interpolation);
}

static void wait_for_map(struct newm_view* view){
    enum newm_kind kind = view->initial_kind;
    init(view);
    if(kind != view->initial_kind) return;

    const struct newm_down* initial = &view->initial;
    bool other_size = initial->width > 0 && initial->height > 0 && view->up.width > 0 && view->up.height > 0 &&
        (view->up.width != initial->width || view->up.height != initial->height);
    if(other_size && newm_now() - view->created < RESIZE_PATIENCE){
        view->pending_size = true;
        view->layout->views_waiting = true;
        newm_layout_schedule_tick(view->layout, RESIZE_PATIENCE);
        return;
    }
    if(view->up.mapped && !view->waiting_for_show){
        struct newm_change* change = newm_animate(view->layout, conf.anim_time, show);
        change->view = view->id;
        change->overlay_safe = view->initial_kind == NEWM_KIND_PANEL || view->initial_kind == NEWM_KIND_LAYER;
        view->waiting_for_show = true;
    }
}

static struct newm_view* find_next(const struct newm_view* view, const struct newm_view_state* s);

/* Launchers which are always mapped ask for it when they are shown, and give it back when they are hidden */
static void handle_keyboard_interactivity(struct newm_view* view){
    struct newm_layout* layout = view->layout;
    if(view->up.constraints[9]){
        newm_view_focus(view);
        newm_focus_update(layout, view, NULL);
    }else if(view->up.focused){
        struct newm_view* next = find_next(view, newm_state_view(layout->state, view->id));
        if(next){
            newm_view_focus(next);
            newm_focus_update(layout, next, NULL);
        }else{
            wm_seat_clear_focus(view->wm_view->super.wm_server->wm_seat);
            newm_focus_clear(layout);
        }
    }
}

void newm_view_update(struct newm_view* view){
    struct newm_up last = view->up;
    bool changed = update_up(view);
    if(!changed && !view->damaged){
        if(view->layout->pending_focus == view->id || view->pending_close || view->pending_fullscreen >= 0) apply(view, &view->down, false);
        return;
    }
    view->damaged = false;

    if(view->mapped && view->initial_kind == NEWM_KIND_LAYER && view->panel == NEWM_PANEL_NONE && view->up.constraints[9] != last.constraints[9]){
        handle_keyboard_interactivity(view);
    }

    bool decorations = false;
    if(view->up.focused != last.focused){
        if(view->up.focused) handle_focused(view);
        decorations = true;
    }
    if(view->up.width != last.width || view->up.height != last.height){
        handle_resized(view);
        decorations = true;
    }
    if(decorations) newm_view_damage_decorations(view);

    struct newm_down down;
    if(!view->mapped){
        wait_for_map(view);
        down = view->initial;
    }else{
        validate_animation(view);
        if(view->anim.active){
            down = newm_anim_frame(view->layout, &view->anim);
            view->damaged = true;
        }else{
            newm_view_reduce(view, view->layout->state, &down);
            view->anim.displayed = down;
            view->anim.has_displayed = true;
        }
    }
    view->wm_view->super.animated = view->anim.active;
    bool force_size = view->pending_size;
    view->pending_size = false;
    apply(view, &down, force_size);
}

void newm_view_create(struct newm_layout* layout, struct wm_view* wm_view){
    struct newm_view* view = calloc(1, sizeof(struct newm_view));
    if(!view) abort();
    view->layout = layout;
    view->wm_view = wm_view;
    view->id = wm_view->id;
    view->panel = NEWM_PANEL_NONE;
    view->created = newm_now();
    view->pending_fullscreen = -1;
    wl_list_init(&view->ssds);
    wl_list_insert(layout->views.prev, &view->link);
    wl_list_init(&view->focus_link);
    wl_list_init(&view->marks);
    wl_list_init(&view->scratchpad_link);
    wm_view->data = view;
    layout->n_views++;
    index_views(layout);

    update_up(view);
    init(view);
    apply(view, &view->initial, true);
    newm_layout_request_frame();
}

void newm_view_animate(struct newm_view* view, const struct newm_state* from, const struct newm_state* to, double duration){
    struct newm_down current, next;
    newm_view_reduce(view, from, &current);
    newm_view_reduce(view, to, &next);
    struct newm_interpolation interpolation = newm_interpolate_view(view->layout, &current, &next);
    newm_anim_start(view->layout, &view->anim, &interpolation, duration);
    view->wm_view->super.animated = view->anim.active;
    view->damaged = true;
    int geometry[4] = { view->up.offset_x, view->up.offset_y, view->up.width, view->up.height };
    memcpy(view->anim_geometry, geometry, sizeof(geometry));

    /* How much larger than the window they are */
    bool follows = next.floating != 1;
    if(view->shadow){
        double x = newm_to_number(newm_at(conf.shadow_offset, 0), 0.), y = newm_to_number(newm_at(conf.shadow_offset, 1), 4.), size = conf.shadow_size;
        newm_widget_animate(view->shadow, from, to, duration, follows ? &(struct newm_box){ size - x, size - y, size + x, size + y } : NULL);
    }
    if(view->blur) newm_widget_animate(view->blur, from, to, duration, follows ? &(struct newm_box){ 0 } : NULL);
    struct newm_widget* ssd;
    wl_list_for_each(ssd, &view->ssds, group_link) newm_widget_animate(ssd, from, to, duration, NULL);
}

void newm_view_focus(struct newm_view* view){
    view->layout->pending_focus = view->id;
    newm_layout_request_frame();
}

void newm_view_reconfigure(struct newm_view* view){
    load_rules(view);
    newm_view_destroy_decorations(view);
    newm_view_validate_decorations(view, -1);
    view->damaged = true;
}

/*
 * Closing
 */
struct newm_view* newm_view_used_before(const struct newm_view* view, const struct newm_state* state, int ws){
    struct newm_view* other;
    wl_list_for_each(other, &view->layout->focus_order, focus_link){
        const struct newm_view_state* s = newm_state_view(state, other->id);
        if(other != view && s && s->ws == ws && !s->hidden && !s->swallowed) return other;
    }
    return NULL;
}

static struct newm_view* find_next(const struct newm_view* view, const struct newm_view_state* s){
    struct newm_layout* layout = view->layout;
    if(view->parent){
        struct newm_view* parent = view->parent;
        while(!newm_view_is_tiled(parent, layout->state) && parent->parent) parent = parent->parent;
        const struct newm_view_state* parent_state = newm_state_view(layout->state, parent->id);
        if(!parent_state || !parent_state->hidden) return parent;
    }

    const struct newm_ws_state* ws_state = newm_state_workspace(layout->state, s->ws);
    if(s->is_layer){
        /* E.g. a launcher has been closed, go to what it has opened, or back to where we were */
        struct newm_view* opened = newm_view_find(layout, layout->focus.view);
        if(opened && opened != view && newm_state_view(layout->state, opened->id)) return opened;
        const struct newm_workspace* ws = newm_layout_workspace(layout, s->ws);
        struct newm_view* before = ws ? newm_view_find(layout, ws->focus_before_layer) : NULL;
        const struct newm_view_state* before_state = before ? newm_state_view(layout->state, before->id) : NULL;
        if(before_state && before_state->ws == s->ws && !before_state->hidden) return before;
    }

    /* Back to where it has been opened, unless something else has been used since */
    struct newm_view* before = newm_view_used_before(view, layout->state, s->ws);
    if(before && before->id == view->opened_from) return before;

    double i = s->is_tiled ? s->i + s->w / 2. : s->float_i, j = s->is_tiled ? s->j + s->h / 2. : s->float_j;
    if(s->is_layer || ws_state->pinned == view->id){
        i = ws_state->i + newm_state_columns(ws_state, ws_state->size).free / 2.;
        j = ws_state->j + ws_state->size / 2.;
    }
    struct newm_view* best = NULL;
    double best_distance = INFINITY;
    for(size_t v=0; v<layout->state->n_views; v++){
        const struct newm_view_state* other = &layout->state->views[v];
        if(other->ws != s->ws || !other->is_tiled || other->id == view->id) continue;
        double distance = pow(other->i + other->w / 2. - i, 2.) + pow(other->j + other->h / 2. - j, 2.);
        struct newm_view* candidate = distance < best_distance ? newm_view_find(layout, other->id) : NULL;
        if(!candidate) continue;
        best = candidate;
        best_distance = distance;
    }
    if(!best && ws_state->pinned != view->id) best = newm_view_find(layout, ws_state->pinned);
    return best ? best : before;
}

static void close_view(struct newm_layout* layout, struct newm_change* change, struct newm_state** initial, struct newm_state** final){
    struct newm_state* state = newm_state_copy(layout->state);
    struct newm_view* next = newm_view_find(layout, change->view);
    newm_state_unswallow(state, change->other);
    const struct newm_view_state* closed = newm_state_view(state, change->other);
    const struct newm_ws_state* closed_ws = closed ? newm_state_workspace(state, closed->ws) : NULL;
    if(change->i && closed_ws && closed_ws->before_fullscreen.view == closed->id) newm_state_leave_fullscreen(state, closed->ws, false);
    if(next) newm_state_look_at(state, next->id);
    newm_state_remove_view(state, change->other);
    newm_state_constrain_all(state);
    const struct newm_view_state* s = next ? newm_state_view(state, next->id) : NULL;
    struct newm_ws_state* ws = s ? newm_state_workspace(state, s->ws) : NULL;
    if(ws && !ws->overview && ws->size == change->viewpoint.size){
        ws->i = s->i + change->viewpoint.i;
        ws->j = s->j + change->viewpoint.j;
        newm_state_constrain(state, ws->handle);
        newm_state_look_at(state, next->id);
    }
    if(next){
        newm_focus_update(layout, next, state);
        newm_view_focus(next);
    }else if(change->flag){
        newm_focus_clear(layout);
    }
    *final = state;
}

void newm_view_destroy(struct newm_view* view){
    struct newm_layout* layout = view->layout;
    const struct newm_view_state* s = newm_state_view(layout->state, view->id);
    if(s){
        struct newm_view* next = view->up.focused ? find_next(view, s) : NULL;
        struct newm_change* change = newm_animate(layout, conf.anim_time, close_view);
        change->view = next ? next->id : 0;
        change->other = view->id;
        change->flag = view->up.focused;
        change->i = view->opened_fullscreen;
        if(next && next->id == view->opened_from && next == newm_view_used_before(view, layout->state, s->ws)) change->viewpoint = view->opened_at;
    }

    newm_overlay_forget_view(layout, view->id);
    newm_jump_forget_view(layout, view->id);
    newm_view_destroy_decorations(view);
    newm_view_set_block(view, NULL);
    newm_marks_clear(view);
    wl_list_remove(&view->scratchpad_link);
    wl_list_remove(&view->focus_link);
    wl_list_remove(&view->link);
    layout->n_views--;
    index_views(layout);
    struct newm_view* other;
    wl_list_for_each(other, &layout->views, link) if(other->parent == view) other->parent = NULL;
    view->wm_view->data = NULL;
    if(wm_view_is_inhibiting_idle(view->wm_view)) newm_layout_restart_idle(layout);
    free(view);
}

/*
 * Events of the client
 */
void newm_view_event(struct newm_view* view, const char* event){
    struct newm_layout* layout = view->layout;
    if(!strcmp(event, "request_move")){
        if(view->up.floating) newm_overlay_enter(layout, newm_overlay_move_floating(layout, view));
    }else if(!strcmp(event, "request_activate")){
        if(view->mapped && view->panel == NEWM_PANEL_NONE && !newm_layout_is_locked(layout)) newm_layout_focus_view(layout, view);
    }else if(!strcmp(event, "request_attention")){
        if(!view->up.focused) newm_script_tell_view(view, "window_urgent");
    }else if(!strcmp(event, "request_fullscreen") || !strcmp(event, "request_nofullscreen")){
        bool fullscreen = !strcmp(event, "request_fullscreen");
        if(newm_view_find_focus(layout) == view && conf.view_accept_fullscreen) newm_layout_toggle_fullscreen(layout, fullscreen);
        if(!view->mapped) view->wants_fullscreen = fullscreen;
        view->pending_fullscreen = fullscreen;
        newm_layout_request_frame();
    }else if(!strcmp(event, "request_minimize")){
        if(conf.scratchpad_minimize && view->mapped && view->panel == NEWM_PANEL_NONE) newm_scratchpad_move(view);
    }else if(!strcmp(event, "title")){
        if(view->mapped) newm_script_tell_view(view, "window_title");
    }else if(!strcmp(event, "close")){
        if(view->mapped) newm_script_tell_closed(view);
    }else if(!strcmp(event, "inhibit_idle")){
        newm_layout_restart_idle(layout);
    }
}

/*
 * Swallowing: The terminal a program has been started from takes the place of its window
 */
static pid_t parent_of(pid_t pid){
    char path[64], line[512];
    snprintf(path, sizeof(path), "/proc/%d/stat", pid);
    FILE* file = fopen(path, "re");
    if(!file) return 0;
    int parent = 0;
    /* The name of the program possibly contains anything */
    char* rest = fgets(line, sizeof(line), file) ? strrchr(line, ')') : NULL;
    if(!rest || sscanf(rest, ") %*c %d", &parent) != 1) parent = 0;
    fclose(file);
    return parent;
}

struct newm_view* newm_view_find_swallower(struct newm_view* view){
    pid_t pid = newm_view_pid(view);
    struct newm_view* best = NULL, *other;
    int best_distance = INT_MAX;
    wl_list_for_each(other, &view->layout->views, link){
        if(other == view) continue;
        int distance = 0;
        for(pid_t at = newm_view_pid(other); at > 1; at = parent_of(at), distance++){
            if(at != pid) continue;
            if(distance < best_distance){
                best = other;
                best_distance = distance;
            }
            break;
        }
    }
    return best;
}

void newm_view_toggle_floating(struct newm_view* view, struct newm_state* state){
    struct newm_view_state* s = newm_state_view(state, view->id);
    if(!s || s->is_layer) return;
    const struct newm_workspace* ws = newm_layout_workspace(view->layout, s->ws);
    const struct newm_ws_state* ws_state = newm_state_workspace(state, s->ws);
    if(ws_state->pinned == view->id){
        newm_state_unpin(state, s->ws);
    }else if(s->is_tiled){
        /* What it is asked for, possibly it does not have it yet */
        struct newm_down down;
        newm_view_reduce(view, state, &down);
        s->is_tiled = false;
        s->float_w = down.width;
        s->float_h = down.height;
        s->float_i = s->i + .1;
        s->float_j = s->j - .1;
    }else{
        newm_scratchpad_leave(view, state);
        double padding = ws_state->fullscreen ? 0. : conf.view_padding, size = ws_state->size_origin ? ws_state->size_origin : ws_state->size;
        s->is_tiled = true;
        s->w = max(1., rint((s->float_w + 2. * padding) / ws->width * newm_state_columns(ws_state, size).total));
        s->h = max(1., rint((s->float_h + 2. * padding) / tiles_height(ws, ws_state) * size));
        s->i = rint(s->float_i);
        s->j = rint(s->float_j);
    }
    newm_view_validate_decorations(view, !s->is_tiled);
}

struct newm_workspace* newm_view_closest_workspace(struct newm_view* view, struct newm_workspace* ws, double* i, double* j, double* w, double* h){
    struct newm_layout* layout = view->layout;
    const struct newm_state* state = layout->state;
    const struct newm_ws_state* ws_state = newm_state_workspace(state, ws->handle);
    bool floating = newm_view_is_float(view, state);
    struct newm_view_state s = { .id = view->id, .is_tiled = !floating, .stack_len = 1, .i = *i, .j = *j, .w = *w, .h = *h,
        .float_i = *i, .float_j = *j, .float_w = *w, .float_h = *h };
    struct newm_box box = floating ? reduce_floating(view, state, &s, ws, ws_state).box : reduce_tiled(view, state, &s, ws, ws_state, false).box;
    double cx = box.x + box.w / 2., cy = box.y + box.h / 2., border = conf.view_border_ws_switch;
    if(ws->x - border <= cx && cx <= ws->x + ws->width + border && ws->y - border <= cy && cy <= ws->y + ws->height + border) return ws;

    struct newm_workspace* other = newm_layout_workspace_at(layout, cx, cy);
    if(!other || other == ws) return ws;
    const struct newm_ws_state* other_state = newm_state_workspace(state, other->handle);

    /* Where it would be at the origin tells how far to go */
    s.i = s.j = s.float_i = s.float_j = 0.;
    double height = other->height, total = newm_state_columns(other_state, other_state->size).total;
    if(floating){
        box = reduce_floating(view, state, &s, other, other_state).box;
    }else{
        height = tiles_height(other, other_state);
        /* Keep the size when moving to an overview or leaving one */
        if(!other_state->overview && !ws_state->overview){
            s.w = max(1., min(newm_state_columns(other_state, other_state->size).free, rint(box.w * total / other->width)));
            s.h = max(1., min(other_state->size, rint(box.h * other_state->size / other->height)));
        }
        box = reduce_tiled(view, state, &s, other, other_state, false).box;
        *w = s.w;
        *h = s.h;
    }
    *i = (cx - box.x - box.w / 2.) * total / other->width;
    *j = (cy - box.y - box.h / 2.) * other_state->size / height;
    return other;
}
