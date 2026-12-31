#include <math.h>
#include <stdlib.h>
#include <string.h>
#include <wlr/util/log.h>

#include "wm/wm.h"

#include "layout.h"
#include "minmax.h"

/*
 * Overlays take over the input: While they are active the state is changed directly, frame by frame, instead of by animations.
 */
enum type { MOVE_RESIZE, MOVE_FLOATING, SWIPE, ZOOM, LAUNCHER, JUMP };

struct transition {
    bool active;
    double from_x, from_y, to_x, to_y, started, duration;
};

struct newm_overlay {
    enum type type;
    bool ready, closing;
    int ws;
    uint64_t view; // Possibly 0

    struct newm_gesture* gesture; // In progress, owned by whoever noticed it
    enum { NOTHING, MOVE, RESIZE } mode; // What the gesture does
    bool smoothed;
    double x, y, d2s, smoothed_at; // Values of the gesture without jitter
    double last_x, last_y;

    struct newm_grid grid_i, grid_j, grid_w, grid_h;
    double i, j, w, h;
    double size, columns, initial_size; // On the screen: Rows, columns

    /* MOVE_RESIZE */
    double di, dj; // Since the workspace has been changed
    bool resized;
    struct newm_view_state before; // Being resized
    struct newm_hysteresis hyst_w, hyst_h;
    struct transition position, extent, viewpoint;

    /* MOVE_FLOATING */
    bool follows_cursor;
    double cursor_x, cursor_y;

    /* SWIPE */
    enum { UNDECIDED, HORIZONTAL, VERTICAL } axis;
    bool fixed_i, fixed_j; // Nothing to see there

    /* ZOOM */
    bool has_corner;
    double corner_i, corner_j; // Bottom right of the focused window, to be kept visible

    /* LAUNCHER */
    bool opened;

    /* JUMP */
    struct newm_jump* jump;
};

static const char* binding(const struct newm_value* conf_value, size_t index, const char* fallback){
    return conf_value ? newm_to_string(newm_at(conf_value, index), NULL) : fallback;
}

static bool is_bound(const struct newm_gesture* gesture, const struct newm_value* conf_value, size_t index, const char* fallback){
    const char* kind = binding(conf_value, index, fallback);
    return kind && !strcmp(kind, gesture->kind);
}

static bool is_move(const struct newm_gesture* gesture){ return is_bound(gesture, conf.bind_move_resize, 1, "move-1"); }
static bool is_resize(const struct newm_gesture* gesture){ return is_bound(gesture, conf.bind_move_resize, 2, "swipe-2"); }
static bool is_swipe(const struct newm_gesture* gesture){ return is_bound(gesture, conf.bind_swipe, 1, "swipe-3"); }
static bool is_zoom(const struct newm_gesture* gesture){ return is_bound(gesture, conf.bind_swipe_to_zoom, 1, "swipe-4"); }
static bool is_launcher(const struct newm_gesture* gesture){ return is_bound(gesture, conf.bind_launcher, 1, "swipe-5"); }

static bool has_move_modifier(uint32_t modifiers){
    return newm_has_modifier(modifiers, binding(conf.bind_move_resize, 0, "L"));
}

static struct newm_overlay* create(enum type type, int ws, uint64_t view, struct newm_gesture* gesture){
    struct newm_overlay* overlay = calloc(1, sizeof(struct newm_overlay));
    if(!overlay) abort();
    overlay->type = type;
    overlay->ws = ws;
    overlay->view = view;
    overlay->gesture = gesture;
    return overlay;
}

void newm_overlay_free(struct newm_overlay* overlay){
    newm_jump_free(overlay->jump);
    free(overlay);
}

struct newm_overlay* newm_overlay_jump(struct newm_layout* layout, struct newm_jump* jump){
    struct newm_overlay* overlay = create(JUMP, newm_layout_active_workspace(layout)->handle, 0, NULL);
    overlay->jump = jump;
    return overlay;
}

struct newm_overlay* newm_overlay_launcher(struct newm_layout* layout){
    return create(LAUNCHER, newm_layout_active_workspace(layout)->handle, 0, NULL);
}

struct newm_overlay* newm_overlay_move_floating(struct newm_layout* layout, struct newm_view* view){
    return create(MOVE_FLOATING, newm_layout_active_workspace(layout)->handle, view->id, NULL);
}

bool newm_overlay_is_launcher(const struct newm_overlay* overlay){
    return overlay && overlay->type == LAUNCHER;
}

bool newm_overlay_ready(struct newm_layout* layout){
    return layout->overlay && layout->overlay->ready;
}

bool newm_overlay_waits(const struct newm_overlay* overlay){
    return overlay->type == JUMP;
}

/*
 * MOVE_RESIZE
 */
static void begin_gesture(struct newm_overlay* overlay, struct newm_gesture* gesture){
    overlay->gesture = gesture;
    overlay->smoothed = false;
    overlay->last_x = overlay->last_y = 0.;
}

static struct newm_view_state* view_state(struct newm_layout* layout, struct newm_overlay* overlay){
    return newm_state_view(layout->state, overlay->view);
}

static void begin_move_resize(struct newm_layout* layout, struct newm_overlay* overlay, bool resize){
    struct newm_view_state* s = view_state(layout, overlay);
    if(!s) return;
    overlay->mode = resize ? RESIZE : MOVE;
    overlay->position.active = false;
    if(resize) overlay->extent.active = false;
    overlay->ws = s->ws;
    const struct newm_ws_state* ws = newm_state_workspace(layout->state, s->ws);
    overlay->size = ws->size;
    overlay->columns = newm_state_columns(ws, ws->size).total;
    if(resize && !overlay->resized) overlay->before = *s;
    overlay->resized = resize;
    overlay->i = s->i;
    overlay->j = s->j;
    overlay->w = s->w;
    overlay->h = s->h;
    overlay->di = overlay->dj = 0.;

    s->moving = true;
    s->move_i = s->i;
    s->move_j = s->j;
    s->move_ws = s->ws;
    if(resize){
        s->scaling = true;
        s->scale_w = s->w;
        s->scale_h = s->h;
        overlay->hyst_w = (struct newm_hysteresis){ conf.resize_hyst, rint(s->w) };
        overlay->hyst_h = (struct newm_hysteresis){ conf.resize_hyst, rint(s->h) };
        newm_grid_init(&overlay->grid_w, 1, rint(s->w + 3.), s->w, conf.resize_grid_ovr, conf.resize_grid_m);
        newm_grid_init(&overlay->grid_h, 1, rint(s->h + 3.), s->h, conf.resize_grid_ovr, conf.resize_grid_m);
    }
    newm_grid_init(&overlay->grid_i, rint(s->i - 3.), rint(s->i + 3.), s->i, conf.move_grid_ovr, conf.move_grid_m);
    newm_grid_init(&overlay->grid_j, rint(s->j - 3.), rint(s->j + 3.), s->j, conf.move_grid_ovr, conf.move_grid_m);
    newm_layout_damage(layout);
}

static void move_to(struct newm_layout* layout, struct newm_overlay* overlay, double* i, double* j){
    struct newm_view* view = newm_view_find(layout, overlay->view);
    double from_i = *i, from_j = *j;
    struct newm_workspace* ws = newm_view_closest_workspace(view, newm_layout_workspace(layout, overlay->ws), i, j, &overlay->w, &overlay->h);
    if(ws->handle == overlay->ws) return;
    overlay->di += *i - from_i;
    overlay->dj += *j - from_j;
    newm_state_move_view(layout->state, overlay->view, ws->handle);
    overlay->ws = ws->handle;
}

static void update_move(struct newm_layout* layout, struct newm_overlay* overlay){
    overlay->i += conf.move_resize_factor * overlay->columns * (overlay->x - overlay->last_x);
    overlay->j += conf.move_resize_factor * overlay->size * (overlay->y - overlay->last_y);
    overlay->last_x = overlay->x;
    overlay->last_y = overlay->y;

    double i = newm_grid_at(&overlay->grid_i, overlay->i, layout->now) + overlay->di;
    double j = newm_grid_at(&overlay->grid_j, overlay->j, layout->now) + overlay->dj;
    move_to(layout, overlay, &i, &j);

    struct newm_view_state* s = view_state(layout, overlay);
    s->i = i;
    s->j = j;
    s->w = overlay->w;
    s->h = overlay->h;
}

/* Below a size of one it starts to grow in the other direction */
static void resize(double position, double extent, double change, double* new_position, double* new_extent){
    double missing = max(0., 1. - (extent + change));
    *new_position = position - missing;
    *new_extent = missing > 0. ? 1. + missing : extent + change;
}

static void update_resize(struct newm_layout* layout, struct newm_overlay* overlay){
    double i, j, w, h;
    resize(overlay->i, overlay->w, conf.move_resize_factor * overlay->columns * overlay->x, &i, &w);
    resize(overlay->j, overlay->h, conf.move_resize_factor * overlay->size * overlay->y, &j, &h);

    struct newm_view_state* s = view_state(layout, overlay);
    s->i = newm_grid_at(&overlay->grid_i, i, layout->now);
    s->j = newm_grid_at(&overlay->grid_j, j, layout->now);
    s->w = newm_grid_at(&overlay->grid_w, w, layout->now);
    s->h = newm_grid_at(&overlay->grid_h, h, layout->now);
    s->scale_w = newm_hysteresis_at(&overlay->hyst_w, s->w);
    s->scale_h = newm_hysteresis_at(&overlay->hyst_h, s->h);
}

static struct transition begin_transition(double from_x, double from_y, double to_x, double to_y, double now, double duration){
    return (struct transition){ from_x != to_x || from_y != to_y, from_x, from_y, to_x, to_y, now, duration };
}

/* Returns false once it is finished, x and y are at their target then */
static bool advance(struct transition* transition, double now, double* x, double* y){
    double at = transition->duration > 0. ? min(1., (now - transition->started) / transition->duration) : 1.;
    *x = transition->from_x + (transition->to_x - transition->from_x) * at;
    *y = transition->from_y + (transition->to_y - transition->from_y) * at;
    transition->active = at < 1.;
    return transition->active;
}

static void finish_move_resize(struct newm_layout* layout, struct newm_overlay* overlay){
    bool was_resize = overlay->mode == RESIZE;
    overlay->mode = NOTHING;
    struct newm_view_state* s = view_state(layout, overlay);
    if(!s) return;

    double ti, tj, tw = 0., th = 0., w, h;
    double i = newm_grid_final(&overlay->grid_i, -1., &ti), j = newm_grid_final(&overlay->grid_j, -1., &tj);
    if(was_resize){
        w = newm_grid_final(&overlay->grid_w, -1., &tw);
        h = newm_grid_final(&overlay->grid_h, -1., &th);
    }else{
        i += overlay->di;
        j += overlay->dj;
        move_to(layout, overlay, &i, &j);
        s = view_state(layout, overlay);
        i = rint(i);
        j = rint(j);
        w = max(1., rint(overlay->w));
        h = max(1., rint(overlay->h));
    }

    double duration = max(max(ti, tj), max(tw, th));
    overlay->position = begin_transition(s->i, s->j, i, j, layout->now, duration);
    overlay->extent = begin_transition(s->w, s->h, w, h, layout->now, duration);
    if(!has_move_modifier(layout->modifiers)) overlay->closing = true;
}

static void frame_move_resize(struct newm_layout* layout, struct newm_overlay* overlay){
    struct newm_view_state* s = view_state(layout, overlay);
    if(!s) return;
    bool in_progress = false;
    if(overlay->position.active) in_progress |= advance(&overlay->position, layout->now, &s->i, &s->j);
    if(overlay->extent.active){
        in_progress |= advance(&overlay->extent, layout->now, &s->w, &s->h);
        if(!overlay->extent.active) s->scaling = false;
    }

    struct newm_ws_state* ws = newm_state_workspace(layout->state, s->ws);
    if(overlay->viewpoint.active){
        in_progress |= advance(&overlay->viewpoint, layout->now, &ws->i, &ws->j);
    }else if(overlay->mode != NOTHING){
        /* Keep it visible */
        double i = rint(s->i), j = rint(s->j);
        double to_i = min(max(ws->i, i + rint(s->w) - newm_state_columns(ws, ws->size).free), i), to_j = min(max(ws->j, j + rint(s->h) - ws->size), j);
        overlay->viewpoint = begin_transition(ws->i, ws->j, to_i, to_j, layout->now, conf.anim_time);
    }
    newm_layout_damage(layout);

    if(!in_progress && overlay->closing) newm_overlay_exit(layout);
}

static struct newm_state* exit_move_resize(struct newm_layout* layout, struct newm_overlay* overlay, double* duration){
    wm_update_cursor(true, WM_CURSOR_MIN, WM_CURSOR_MIN);
    if(!view_state(layout, overlay)) return NULL;
    struct newm_state* state = newm_state_copy(layout->state);
    struct newm_view_state* s = newm_state_view(state, overlay->view);
    s->i = rint(s->i);
    s->j = rint(s->j);
    s->w = max(1., rint(s->w));
    s->h = max(1., rint(s->h));
    s->scaling = s->moving = false;
    if(overlay->resized){
        newm_blocks_fit(layout, state, newm_view_find(layout, overlay->view), &overlay->before);
        newm_state_focus(state, overlay->view);
    }else{
        newm_state_look_at(state, overlay->view);
    }
    newm_state_validate_stacks(state, s->ws, overlay->view);
    *duration = conf.anim_time;
    return state;
}

/*
 * MOVE_FLOATING
 */
static void start_floating(struct newm_layout* layout, struct newm_overlay* overlay){
    struct newm_view_state* s = view_state(layout, overlay);
    if(!s) return;
    overlay->ws = s->ws;
    overlay->i = s->float_i;
    overlay->j = s->float_j;
    overlay->w = s->float_w;
    overlay->h = s->float_h;
    overlay->cursor_x = layout->cursor_x;
    overlay->cursor_y = layout->cursor_y;
    s->scaling = true;
    s->scale_w = s->float_w;
    s->scale_h = s->float_h;
}

/* dx, dy: Relative to the size of the workspace */
static void change_floating(struct newm_layout* layout, struct newm_overlay* overlay, bool resize, double dx, double dy){
    struct newm_view* view = newm_view_find(layout, overlay->view);
    struct newm_workspace* ws = newm_layout_workspace(layout, overlay->ws);
    if(!view || !ws || !view_state(layout, overlay)) return;

    if(resize){
        overlay->w = max(1., overlay->w + dx * ws->width);
        overlay->h = max(1., overlay->h + dy * ws->height);
    }else{
        const struct newm_ws_state* ws_state = newm_state_workspace(layout->state, ws->handle);
        overlay->i += dx * newm_state_columns(ws_state, ws_state->size).total;
        overlay->j += dy * ws_state->size;
        overlay->cursor_x += dx * ws->width;
        overlay->cursor_y += dy * ws->height;
    }

    ws = newm_view_closest_workspace(view, ws, &overlay->i, &overlay->j, &overlay->w, &overlay->h);
    if(ws->handle != overlay->ws){
        newm_state_move_view(layout->state, overlay->view, ws->handle);
        overlay->ws = ws->handle;
    }
    struct newm_view_state* s = view_state(layout, overlay);
    s->float_i = overlay->i;
    s->float_j = overlay->j;
    s->float_w = rint(overlay->w);
    s->float_h = rint(overlay->h);
    newm_layout_damage(layout);
}

static struct newm_state* exit_floating(struct newm_layout* layout, struct newm_overlay* overlay, double* duration){
    wm_update_cursor(true, overlay->cursor_x, overlay->cursor_y);
    if(!view_state(layout, overlay)) return NULL;
    struct newm_state* state = newm_state_copy(layout->state);
    newm_state_view(state, overlay->view)->scaling = false;
    newm_state_constrain_all(state);
    *duration = conf.anim_time;
    return state;
}

/*
 * SWIPE
 */
static void apply_swipe(struct newm_layout* layout, struct newm_overlay* overlay){
    struct newm_ws_state* ws = newm_state_workspace(layout->state, overlay->ws);
    if(!overlay->fixed_i) ws->i = newm_grid_at(&overlay->grid_i, overlay->i, layout->now);
    if(!overlay->fixed_j) ws->j = newm_grid_at(&overlay->grid_j, overlay->j, layout->now);
    newm_layout_damage(layout);
}

/* i and j are where the viewpoint is, w and h where it has been in the beginning */
static void start_swipe(struct newm_layout* layout, struct newm_overlay* overlay){
    struct newm_ws_state* ws = newm_state_workspace(layout->state, overlay->ws);
    struct newm_columns columns = newm_state_columns(ws, ws->size);
    overlay->size = ws->size;
    overlay->columns = columns.total;
    overlay->i = overlay->w = ws->i;
    overlay->j = overlay->h = ws->j;

    struct newm_extent extent = newm_state_extent(layout->state, overlay->ws);
    int min_i = rint(extent.min_i), min_j = rint(extent.min_j);
    int max_i = rint(extent.max_i) - rint(columns.free) + 1, max_j = rint(extent.max_j) - rint(ws->size) + 1;
    overlay->fixed_i = max_i < min_i;
    overlay->fixed_j = max_j < min_j;
    newm_grid_init(&overlay->grid_i, min_i, max_i, ws->i, conf.swipe_grid_ovr, conf.swipe_grid_m);
    newm_grid_init(&overlay->grid_j, min_j, max_j, ws->j, conf.swipe_grid_ovr, conf.swipe_grid_m);
    apply_swipe(layout, overlay);
}

static void update_swipe(struct newm_layout* layout, struct newm_overlay* overlay){
    double factor_i = conf.swipe_factor * overlay->columns, factor_j = conf.swipe_factor * overlay->size;
    if(overlay->axis == UNDECIDED && hypot(overlay->x, overlay->y) > conf.swipe_lock_dist){
        overlay->axis = fabs(overlay->x) > fabs(overlay->y) ? HORIZONTAL : VERTICAL;
        /* Starts at rest */
        if(overlay->axis == HORIZONTAL) overlay->w += factor_i * overlay->x;
        else overlay->h += factor_j * overlay->y;
    }
    if(overlay->axis == HORIZONTAL) overlay->i = overlay->w - factor_i * overlay->x;
    if(overlay->axis == VERTICAL) overlay->j = overlay->h - factor_j * overlay->y;
    apply_swipe(layout, overlay);
}

/* Continue with the window closest to the focused one if that is not visible anymore, wherever the cursor is */
static void focus_visible(struct newm_layout* layout, const struct newm_state* state, const struct newm_ws_state* ws){
    const struct newm_view* focused = newm_view_focused(layout);
    const struct newm_view_state* from = focused ? newm_state_view(state, focused->id) : NULL;
    if(!from || from->ws != ws->handle || !from->is_tiled || ws->pinned == focused->id) return;

    double columns = newm_state_columns(ws, ws->size).free, best_distance = INFINITY;
    struct newm_view* best = NULL, *view;
    wl_list_for_each(view, &layout->views, link){
        const struct newm_view_state* s = newm_state_view(state, view->id);
        if(!s || s->ws != ws->handle || !s->is_tiled || ws->pinned == view->id) continue;
        if(s->i >= ws->i + columns || s->i + s->w <= ws->i || s->j >= ws->j + ws->size || s->j + s->h <= ws->j) continue;
        if(view == focused) return;
        double distance = hypot(s->i + s->w / 2. - from->i - from->w / 2., s->j + s->h / 2. - from->j - from->h / 2.);
        if(distance > best_distance || (distance == best_distance && view->focused_at < best->focused_at)) continue;
        best = view;
        best_distance = distance;
    }
    if(best) newm_view_focus(best);
}

static struct newm_state* exit_swipe(struct newm_layout* layout, struct newm_overlay* overlay, double* duration){
    if(overlay->axis == UNDECIDED) return NULL;
    struct newm_state* state = newm_state_copy(layout->state);
    struct newm_ws_state* ws = newm_state_workspace(state, overlay->ws);
    double max_throw = overlay->size - conf.grid_min_dist, ti, tj;
    double i = newm_grid_final(&overlay->grid_i, max_throw, &ti), j = newm_grid_final(&overlay->grid_j, max_throw, &tj);
    /* The other direction did not move */
    ws->i = overlay->axis == HORIZONTAL ? i : rint(overlay->w);
    ws->j = overlay->axis == VERTICAL ? j : rint(overlay->h);
    *duration = overlay->axis == HORIZONTAL ? ti : tj;
    focus_visible(layout, state, ws);
    return state;
}

/*
 * ZOOM
 */
static void apply_zoom(struct newm_layout* layout, struct newm_overlay* overlay){
    struct newm_ws_state* ws = newm_state_workspace(layout->state, overlay->ws);
    ws->size_origin = newm_hysteresis_at(&overlay->hyst_w, ws->size);
    ws->size = newm_grid_at(&overlay->grid_w, overlay->size, layout->now);
    if(overlay->has_corner){
        ws->i = max(overlay->i, overlay->corner_i - newm_state_columns(ws, ws->size).free);
        ws->j = max(overlay->j, overlay->corner_j - ws->size);
    }
    newm_state_constrain(layout->state, overlay->ws);
    newm_layout_damage(layout);
}

static void start_zoom(struct newm_layout* layout, struct newm_overlay* overlay){
    struct newm_ws_state* ws = newm_state_workspace(layout->state, overlay->ws);
    overlay->i = ws->i;
    overlay->j = ws->j;
    overlay->size = ws->size;
    overlay->initial_size = rint(ws->size);

    /* The focused window, or the one it belongs to, has to stay on the screen */
    struct newm_view* view = newm_view_focused(layout);
    overlay->view = view ? view->id : 0;
    while(view && newm_view_is_float(view, layout->state)) view = view->parent;
    const struct newm_view_state* s = view ? newm_state_view(layout->state, view->id) : NULL;
    double min_size = 1.;
    if(s){
        double extent = rint(max(newm_state_size_for(ws, s->w), s->h));
        min_size = extent > 0. && extent < overlay->initial_size ? extent : overlay->initial_size;
        if(!s->is_tiled) min_size = 1.;
        if(s->is_tiled && ws->i + newm_state_columns(ws, ws->size).free > s->i + s->w - .1 && ws->j + ws->size > s->j + s->h - .1){
            overlay->has_corner = true;
            overlay->corner_i = s->i + s->w;
            overlay->corner_j = s->j + s->h;
        }
    }
    newm_grid_init(&overlay->grid_w, min_size, overlay->initial_size + 1., overlay->initial_size, conf.zoom_grid_ovr, conf.zoom_grid_m);
    overlay->hyst_w = (struct newm_hysteresis){ conf.zoom_hyst, rint(ws->size) };
    apply_zoom(layout, overlay);
}

static struct newm_state* exit_zoom(struct newm_layout* layout, struct newm_overlay* overlay, double* duration){
    struct newm_state* state = newm_state_copy(layout->state);
    struct newm_ws_state* ws = newm_state_workspace(state, overlay->ws);
    ws->size = newm_grid_final(&overlay->grid_w, -1., duration);
    ws->size_origin = 0.;
    double size = ws->size;
    if(size != overlay->initial_size) newm_state_leave_fullscreen(state, overlay->ws, true);
    if(overlay->view) newm_state_focus(state, overlay->view);
    return state;
}

/*
 * LAUNCHER
 */
static void focus_launcher(struct newm_layout* layout){
    struct newm_view* view;
    wl_list_for_each(view, &layout->views, link){
        if(view->panel != NEWM_PANEL_LAUNCHER) continue;
        newm_view_focus(view);
        return;
    }
    wlr_log(WLR_ERROR, "There is no launcher panel");
}

static void update_launcher(struct newm_layout* layout, struct newm_overlay* overlay){
    double opened = min(1., overlay->d2s * conf.launcher_factor);
    layout->state->launcher_perc = overlay->opened ? 1. - opened : opened;
    newm_layout_damage(layout);
}

/*
 * All of them
 */
static void handle_entered(struct newm_layout* layout){
    if(!layout->overlay) return;
    layout->overlay->ready = true;
    layout->overlay->opened = true;
}

void newm_overlay_start(struct newm_layout* layout, struct newm_overlay* overlay){
    newm_keys_reset(&layout->keys);
    layout->overlay = overlay;
    overlay->ready = true;
    if(!newm_layout_workspace(layout, overlay->ws)) overlay->ws = layout->workspaces[0].handle;

    switch(overlay->type){
    case MOVE_RESIZE:
        wm_update_cursor(false, WM_CURSOR_MIN, WM_CURSOR_MIN);
        begin_move_resize(layout, overlay, overlay->gesture && is_resize(overlay->gesture));
        break;
    case MOVE_FLOATING:
        wm_update_cursor(false, WM_CURSOR_MIN, WM_CURSOR_MIN);
        overlay->follows_cursor = !overlay->gesture;
        if(overlay->gesture) overlay->mode = is_resize(overlay->gesture) ? RESIZE : MOVE;
        start_floating(layout, overlay);
        break;
    case SWIPE:
        start_swipe(layout, overlay);
        break;
    case ZOOM:
        start_zoom(layout, overlay);
        break;
    case LAUNCHER:
        focus_launcher(layout);
        if(!overlay->gesture){
            overlay->ready = false;
            struct newm_state* state = newm_state_copy(layout->state);
            state->launcher_perc = 1.;
            newm_animate_to(layout, state, conf.anim_time, handle_entered);
        }
        return;
    case JUMP:
        newm_jump_start(layout, overlay->jump);
        return;
    }

    /* Too late */
    if(!overlay->gesture && !overlay->follows_cursor) newm_overlay_exit(layout);
}

bool newm_overlay_enter(struct newm_layout* layout, struct newm_overlay* overlay){
    struct newm_change* change;
    bool occupied = layout->overlay;
    wl_list_for_each(change, &layout->changes, link) occupied |= change->overlay != NULL;
    if(occupied){
        newm_overlay_free(overlay);
        return false;
    }
    change = calloc(1, sizeof(struct newm_change));
    if(!change) abort();
    change->overlay = overlay;
    wl_list_insert(layout->changes.prev, &change->link);
    newm_layout_schedule_tick(layout, 0.);
    return true;
}

static void handle_exited(struct newm_layout* layout){
    enum type type = layout->overlay->type;
    if(type == SWIPE || type == ZOOM) wm_update_cursor(true, WM_CURSOR_MIN, WM_CURSOR_MIN);
    newm_overlay_free(layout->overlay);
    layout->overlay = NULL;
    newm_gestures_reset(layout);
    newm_layout_schedule_tick(layout, 0.);
}

void newm_overlay_exit(struct newm_layout* layout){
    struct newm_overlay* overlay = layout->overlay;
    if(!overlay || !overlay->ready) return;
    overlay->ready = false;
    overlay->gesture = NULL;

    struct newm_state* state = NULL;
    double duration = 0.;
    switch(overlay->type){
    case MOVE_RESIZE: state = exit_move_resize(layout, overlay, &duration); break;
    case MOVE_FLOATING: state = exit_floating(layout, overlay, &duration); break;
    case SWIPE: state = exit_swipe(layout, overlay, &duration); break;
    case ZOOM: state = exit_zoom(layout, overlay, &duration); break;
    case LAUNCHER:
        state = newm_state_copy(layout->state);
        state->launcher_perc = 0.;
        duration = conf.anim_time;
        break;
    case JUMP:
        /* The keys belong to the window again right away */
        newm_jump_finish(layout, overlay->jump);
        handle_exited(layout);
        return;
    }
    if(state) newm_animate_to(layout, state, duration, handle_exited);
    else handle_exited(layout);
}

void newm_overlay_forget_view(struct newm_layout* layout, uint64_t id){
    struct newm_overlay* overlay = layout->overlay;
    if(overlay && overlay->view == id && overlay->ready && (overlay->type == MOVE_RESIZE || overlay->type == MOVE_FLOATING)) newm_overlay_exit(layout);
}

/* The same smoothness for any refresh rate */
static void smooth(struct newm_layout* layout, struct newm_overlay* overlay){
    const struct newm_gesture* gesture = overlay->gesture;
    double keep = overlay->smoothed ? pow(conf.lp_inertia, (layout->now - overlay->smoothed_at) * conf.lp_freq) : 0.;
    overlay->x = keep * overlay->x + (1. - keep) * gesture->delta_x;
    overlay->y = keep * overlay->y + (1. - keep) * gesture->delta_y;
    overlay->d2s = keep * overlay->d2s + (1. - keep) * gesture->delta2_s;
    overlay->smoothed = true;
    overlay->smoothed_at = layout->now;
}

void newm_overlay_frame(struct newm_layout* layout){
    struct newm_overlay* overlay = layout->overlay;
    if(!overlay || !overlay->ready) return;

    if(overlay->gesture && overlay->gesture->has_values){
        smooth(layout, overlay);
        bool has_view = newm_view_find(layout, overlay->view) && view_state(layout, overlay);
        switch(overlay->type){
        case MOVE_RESIZE:
            if(has_view && overlay->mode == MOVE) update_move(layout, overlay);
            if(has_view && overlay->mode == RESIZE) update_resize(layout, overlay);
            break;
        case MOVE_FLOATING:
            if(has_view) change_floating(layout, overlay, overlay->mode == RESIZE, overlay->x - overlay->last_x, overlay->y - overlay->last_y);
            overlay->last_x = overlay->x;
            overlay->last_y = overlay->y;
            break;
        case SWIPE: update_swipe(layout, overlay); break;
        case ZOOM:
            overlay->size = overlay->initial_size - conf.zoom_factor * overlay->y;
            apply_zoom(layout, overlay);
            break;
        case LAUNCHER: update_launcher(layout, overlay); break;
        case JUMP: break;
        }
    }
    if(overlay->type == MOVE_RESIZE) frame_move_resize(layout, overlay);
}

/*
 * Input
 */
bool newm_overlay_gesture(struct newm_layout* layout, struct newm_gesture* gesture){
    if(newm_layout_is_locked(layout)) return false;

    struct newm_overlay* overlay = layout->overlay;
    if(overlay){
        if(!overlay->ready || overlay->gesture) return false;
        switch(overlay->type){
        case MOVE_RESIZE:
            if(overlay->closing || (!is_move(gesture) && !is_resize(gesture))) return false;
            begin_gesture(overlay, gesture);
            begin_move_resize(layout, overlay, is_resize(gesture));
            return true;
        case MOVE_FLOATING:
            if(!is_move(gesture) && !is_resize(gesture)) return false;
            overlay->follows_cursor = false;
            overlay->mode = is_resize(gesture) ? RESIZE : MOVE;
            begin_gesture(overlay, gesture);
            return true;
        case LAUNCHER:
            if(!is_launcher(gesture)) return false;
            begin_gesture(overlay, gesture);
            return true;
        default:
            return false;
        }
    }

    struct newm_workspace* ws = newm_layout_active_workspace(layout);
    uint32_t modifiers = layout->modifiers;
    if(has_move_modifier(modifiers) && (is_move(gesture) || is_resize(gesture))){
        struct newm_view* view = newm_view_focused(layout);
        if(view && newm_view_is_float(view, layout->state)) return newm_overlay_enter(layout, create(MOVE_FLOATING, ws->handle, view->id, gesture));
        if(view && newm_view_is_tiled(view, layout->state)) return newm_overlay_enter(layout, create(MOVE_RESIZE, ws->handle, view->id, gesture));
    }
    if(is_swipe(gesture) && newm_has_modifier(modifiers, binding(conf.bind_swipe, 0, NULL))){
        return newm_overlay_enter(layout, create(SWIPE, ws->handle, 0, gesture));
    }
    if(is_zoom(gesture) && newm_has_modifier(modifiers, binding(conf.bind_swipe_to_zoom, 0, NULL)) && !newm_state_workspace(layout->state, ws->handle)->overview){
        return newm_overlay_enter(layout, create(ZOOM, ws->handle, 0, gesture));
    }
    if(is_launcher(gesture) && newm_has_modifier(modifiers, binding(conf.bind_launcher, 0, NULL))){
        if(!newm_panels_available(NEWM_PANEL_LAUNCHER)){
            if(conf.launcher_action) newm_layout_run(conf.launcher_action);
            return false;
        }
        return newm_overlay_enter(layout, create(LAUNCHER, ws->handle, 0, gesture));
    }
    return false;
}

void newm_gesture_end(struct newm_layout* layout, struct newm_gesture* gesture){
    struct newm_change* change;
    wl_list_for_each(change, &layout->changes, link){
        if(change->overlay && change->overlay->gesture == gesture) change->overlay->gesture = NULL;
    }

    struct newm_overlay* overlay = layout->overlay;
    bool ours = overlay && overlay->gesture == gesture;
    free(gesture);
    if(!ours) return;
    overlay->gesture = NULL;

    switch(overlay->type){
    case MOVE_RESIZE:
        finish_move_resize(layout, overlay);
        break;
    case MOVE_FLOATING:
        overlay->mode = NOTHING;
        if(!has_move_modifier(layout->modifiers)) newm_overlay_exit(layout);
        break;
    case LAUNCHER:
        if(overlay->opened){
            newm_overlay_exit(layout);
        }else{
            overlay->opened = true;
            layout->state->launcher_perc = 1.;
            newm_layout_damage(layout);
            focus_launcher(layout);
        }
        break;
    default:
        newm_overlay_exit(layout);
        break;
    }
}

bool newm_overlay_key(struct newm_layout* layout, bool pressed, const char* keysym){
    if(layout->overlay->type == JUMP){
        if(pressed && newm_jump_key(layout, layout->overlay->jump, keysym)) newm_overlay_exit(layout);
        return true;
    }
    if(layout->overlay->type != LAUNCHER) return true;
    if(strcmp(keysym, "Escape")) return false;
    if(!pressed) newm_overlay_exit(layout);
    return true;
}

bool newm_overlay_modifiers(struct newm_layout* layout, uint32_t modifiers, uint32_t last){
    struct newm_overlay* overlay = layout->overlay;
    if(overlay->type == JUMP) return true;
    if(overlay->type != MOVE_RESIZE && overlay->type != MOVE_FLOATING) return false;
    if(!has_move_modifier(last & ~modifiers)) return false;
    if(!overlay->gesture && !overlay->follows_cursor){
        if(overlay->type == MOVE_RESIZE) overlay->closing = true;
        else newm_overlay_exit(layout);
    }
    return true;
}

void newm_overlay_motion(struct newm_layout* layout, double dx, double dy){
    struct newm_overlay* overlay = layout->overlay;
    if(overlay->type != MOVE_FLOATING || !overlay->follows_cursor) return;
    const struct newm_workspace* ws = newm_layout_workspace(layout, overlay->ws);
    if(ws) change_floating(layout, overlay, false, dx / ws->width, dy / ws->height);
}

bool newm_overlay_button(struct newm_layout* layout){
    if(layout->overlay->type == JUMP && newm_jump_button(layout, layout->overlay->jump)){
        newm_overlay_exit(layout);
        return true;
    }
    if(layout->overlay->type != MOVE_FLOATING || !layout->overlay->follows_cursor) return false;
    newm_overlay_exit(layout);
    return true;
}
