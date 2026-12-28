#include <math.h>

#include "wm/wm_seat.h"
#include "wm/wm_server.h"
#include "wm/wm_view.h"

#include "layout.h"
#include "minmax.h"

bool newm_scratchpad_contains(const struct newm_view* view){
    return !wl_list_empty(&view->scratchpad_link);
}

/* While it is hidden the viewpoint possibly moves, or it is shown on another output */
static void hide(struct newm_view_state* s, const struct newm_ws_state* ws){
    struct newm_columns columns = newm_state_columns(ws, ws->size);
    s->float_i = (columns.left + s->float_i - ws->i) / columns.total;
    s->float_j = (s->float_j - ws->j) / ws->size;
    s->hidden = true;
}

static void reveal(struct newm_view_state* s, const struct newm_ws_state* ws){
    struct newm_columns columns = newm_state_columns(ws, ws->size);
    s->float_i = ws->i - columns.left + s->float_i * columns.total;
    s->float_j = ws->j + s->float_j * ws->size;
    s->hidden = false;
}

static double onto_screen(double position, double extent){
    double center = position + extent / 2.;
    return center >= 0. && center <= 1. ? position : (1. - extent) / 2.;
}

void newm_scratchpad_show(struct newm_view* view, struct newm_state* state){
    struct newm_layout* layout = view->layout;
    int ws = newm_layout_active_workspace(layout)->handle;
    newm_state_set_overview(state, ws, false, 0);
    struct newm_view_state* s = newm_state_view(state, view->id);
    if(!s->hidden) hide(s, newm_state_workspace(state, s->ws));
    newm_state_move_view(state, view->id, ws);
    s = newm_state_view(state, view->id);
    const struct newm_ws_state* ws_state = newm_state_workspace(state, ws);
    s->float_i = onto_screen(s->float_i, s->float_w / ws_state->width);
    s->float_j = onto_screen(s->float_j, s->float_h / ws_state->height);
    reveal(s, ws_state);
    wl_list_remove(&view->scratchpad_link);
    wl_list_insert(&layout->scratchpad, &view->scratchpad_link);
}

void newm_scratchpad_leave(struct newm_view* view, struct newm_state* state){
    struct newm_view_state* s = newm_state_view(state, view->id);
    if(s->hidden) reveal(s, newm_state_workspace(state, s->ws));
    wl_list_remove(&view->scratchpad_link);
    wl_list_init(&view->scratchpad_link);
}

static struct newm_view* used_before(const struct newm_view* view, const struct newm_state* state, int ws){
    struct newm_view* other;
    wl_list_for_each(other, &view->layout->focus_order, focus_link){
        const struct newm_view_state* s = newm_state_view(state, other->id);
        if(other != view && s && s->ws == ws && !s->hidden && !s->swallowed) return other;
    }
    return NULL;
}

static void put_away(struct newm_view* view, struct newm_state* state){
    struct newm_layout* layout = view->layout;
    struct newm_view_state* s = newm_state_view(state, view->id);
    if(s->hidden) return;
    int ws = s->ws;
    bool overview = newm_state_workspace(state, ws)->overview;
    if(overview) newm_state_set_overview(state, ws, false, 0);

    const struct newm_ws_state* ws_state = newm_state_workspace(state, ws);
    if(ws_state->pinned == view->id) newm_state_unpin(state, ws);
    if(s->is_tiled){
        newm_layout_leave_fullscreen(layout, state, ws);
        newm_view_toggle_floating(view, state);
        double w = min(1., max(.1, conf.scratchpad_w)), h = min(1., max(.1, conf.scratchpad_h));
        s->float_w = rint(w * ws_state->width);
        s->float_h = rint(h * ws_state->height);
        struct newm_columns columns = newm_state_columns(ws_state, ws_state->size);
        s->float_i = ws_state->i - columns.left + (1. - w) / 2. * columns.total;
        s->float_j = ws_state->j + (1. - h) / 2. * ws_state->size;
    }
    hide(s, ws_state);
    wl_list_remove(&view->scratchpad_link);
    wl_list_insert(layout->scratchpad.prev, &view->scratchpad_link);

    newm_state_constrain(state, ws);
    if(newm_view_find_focus(layout) == view){
        struct newm_view* next = used_before(view, state, ws);
        if(next){
            newm_state_focus(state, next->id);
            newm_focus_update(layout, next, state);
            newm_view_focus(next);
        }else{
            wm_seat_clear_focus(view->wm_view->super.wm_server->wm_seat);
            newm_focus_clear(layout);
        }
    }
    if(overview) newm_state_set_overview(state, ws, true, 0);
}

static void reduce_move(struct newm_layout* layout, struct newm_change* change, struct newm_state** initial, struct newm_state** final){
    struct newm_view* view = newm_view_find(layout, change->view);
    if(!view || !newm_state_view(layout->state, view->id)) return;
    *final = newm_state_copy(layout->state);
    put_away(view, *final);
}

void newm_scratchpad_move(struct newm_view* view){
    newm_animate(view->layout, conf.anim_time, reduce_move)->view = view->id;
}

static void reduce_toggle(struct newm_layout* layout, struct newm_change* change, struct newm_state** initial, struct newm_state** final){
    struct newm_view* focused = newm_view_find_focus(layout), *view = newm_view_find(layout, change->view);
    if(!view && focused && newm_scratchpad_contains(focused)) view = focused;
    if(!view && !wl_list_empty(&layout->scratchpad)) view = wl_container_of(layout->scratchpad.next, view, scratchpad_link);
    if(!view || !newm_scratchpad_contains(view)) return;

    *final = newm_state_copy(layout->state);
    if(view == focused && !newm_state_view(layout->state, view->id)->hidden){
        put_away(view, *final);
    }else{
        newm_scratchpad_show(view, *final);
        newm_focus_update(layout, view, *final);
        newm_view_focus(view);
    }
}

void newm_scratchpad_toggle(struct newm_layout* layout, struct newm_view* view){
    newm_animate(layout, conf.anim_time, reduce_toggle)->view = view ? view->id : 0;
}
