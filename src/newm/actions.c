#include <json.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>

#include "wm/wm.h"
#include "wm/wm_ipc.h"
#include "wm/wm_view.h"

#include "layout.h"
#include "minmax.h"

/*
 * What a configuration is able to do. One function for each of them, see actions below
 */
struct arguments {
    size_t n;
    struct newm_value* const* at;
    char** error;
};

static struct newm_value* fail(const struct arguments* args, const char* message){
    free(*args->error);
    *args->error = strdup(message);
    return NULL;
}

static double number(const struct arguments* args, size_t index, double fallback){
    if(index >= args->n) return fallback;
    if(newm_type(args->at[index]) == NEWM_STRING) fail(args, "Expected a number");
    return newm_to_number(args->at[index], fallback);
}

static const char* string(const struct arguments* args, size_t index){
    return index < args->n ? newm_to_string(args->at[index], NULL) : NULL;
}

static bool boolean(const struct arguments* args, size_t index, bool fallback){
    return index < args->n ? newm_to_bool(args->at[index], fallback) : fallback;
}

/* An id, or what views() and find_focused_view() return */
static struct newm_view* get_view(struct newm_layout* layout, const struct arguments* args, size_t index){
    const struct newm_value* value = index < args->n ? args->at[index] : NULL;
    if(newm_type(value) == NEWM_TABLE) value = newm_get(value, "id");
    return newm_view_find(layout, newm_to_number(value, 0.));
}

struct newm_value* newm_view_describe(const struct newm_view* view){
    const struct newm_state* state = newm_layout_target(view->layout);
    const struct newm_view_state* s = newm_state_view(state, view->id);
    struct newm_value* table = newm_table();
    newm_table_set(table, "id", newm_number(view->id));
    newm_table_set(table, "title", newm_string(newm_view_title(view)));
    newm_table_set(table, "app_id", newm_string(newm_view_app_id(view)));
    newm_table_set(table, "pid", newm_number(newm_view_pid(view)));
    newm_table_set(table, "focused", newm_bool(view->up.focused));
    newm_table_set(table, "tiled", newm_bool(s && s->is_tiled));
    if(s){
        const struct newm_ws_state* ws = newm_state_workspace(state, s->ws);
        bool pinned = ws && ws->pinned == view->id, floating = !s->is_tiled && !pinned;
        newm_table_set(table, "workspace", newm_number(s->ws));
        newm_table_set(table, "i", newm_number(floating ? s->float_i : s->i));
        newm_table_set(table, "j", newm_number(floating ? s->float_j : s->j));
        newm_table_set(table, "w", newm_number(floating ? s->float_w : pinned ? ws->pinned_w : s->w));
        newm_table_set(table, "h", newm_number(floating ? s->float_h : s->h));
        newm_table_set(table, "hidden", newm_bool(s->hidden));
        if(pinned) newm_table_set(table, "pinned", newm_string(ws->pinned_right ? "right" : "left"));
    }
    newm_table_set(table, "scratchpad", newm_bool(newm_scratchpad_contains(view)));
    struct newm_value* marks = newm_list();
    const struct newm_mark* mark;
    wl_list_for_each(mark, &view->marks, link) newm_list_add(marks, newm_string(mark->name));
    newm_table_set(table, "marks", marks);
    if(view->block) newm_table_set(table, "block", newm_number(view->block->number));
    if(view->block && view->block->name) newm_table_set(table, "block_name", newm_string(view->block->name));
    return table;
}

/*
 * Lists
 */
typedef bool (*filter_t)(const struct newm_view* view, const struct newm_state* state);

static bool is_panel(const struct newm_view* view, const struct newm_state* state){
    return view->panel != NEWM_PANEL_NONE;
}

static bool is_window(const struct newm_view* view, const struct newm_state* state){
    return view->panel == NEWM_PANEL_NONE && view->wm_view->mapped && !newm_view_is_layer(view) && newm_state_view(state, view->id);
}

static bool is_shown(const struct newm_view* view, const struct newm_state* state){
    return is_window(view, state) && !newm_state_view(state, view->id)->hidden;
}

static bool is_on(const struct newm_layout* layout, const struct newm_view* view, int ws){
    const struct newm_view_state* s = newm_state_view(layout->state, view->id);
    return ws < 0 || (s && s->ws == ws);
}

static struct newm_value* list(struct newm_layout* layout, const struct arguments* args, filter_t filter){
    struct newm_value* result = newm_list();
    const struct newm_view* view;
    int ws = number(args, 0, -1.);
    wl_list_for_each(view, &layout->views, link) if(filter(view, layout->state) && is_on(layout, view, ws)) newm_list_add(result, newm_view_describe(view));
    return result;
}

static struct newm_value* views(struct newm_layout* layout, const struct arguments* args){ return list(layout, args, is_window); }
static struct newm_value* tiles(struct newm_layout* layout, const struct arguments* args){ return list(layout, args, newm_view_is_tiled); }
static struct newm_value* floats(struct newm_layout* layout, const struct arguments* args){ return list(layout, args, newm_view_is_float); }
static struct newm_value* panels(struct newm_layout* layout, const struct arguments* args){ return list(layout, args, is_panel); }

static struct newm_value* find_focused_view(struct newm_layout* layout, const struct arguments* args){
    const struct newm_view* view = newm_view_focused(layout);
    return view ? newm_view_describe(view) : NULL;
}

static struct newm_value* get_active_workspace(struct newm_layout* layout, const struct arguments* args){
    return newm_number(newm_layout_active_workspace(layout)->handle);
}

static struct newm_value* outputs(struct newm_layout* layout, const struct arguments* args){
    struct newm_value* result = newm_list();
    for(size_t i=0; i<layout->n_outputs; i++){
        const struct newm_output* output = &layout->outputs[i];
        const struct newm_workspace* ws = newm_layout_workspace_at(layout, output->x, output->y);
        struct newm_value* table = newm_table();
        newm_table_set(table, "name", newm_string(output->name));
        newm_table_set(table, "description", newm_string(output->description));
        newm_table_set(table, "x", newm_number(output->x));
        newm_table_set(table, "y", newm_number(output->y));
        newm_table_set(table, "width", newm_number(output->width));
        newm_table_set(table, "height", newm_number(output->height));
        newm_table_set(table, "scale", newm_number(output->scale));
        if(ws) newm_table_set(table, "workspace", newm_number(ws->handle));
        newm_list_add(result, table);
    }
    return result;
}

static struct newm_value* workspaces(struct newm_layout* layout, const struct arguments* args){
    struct json_object* json = newm_layout_describe_workspaces(layout);
    struct newm_value* result = newm_from_json(json);
    json_object_put(json);
    return result;
}

static struct newm_value* is_locked(struct newm_layout* layout, const struct arguments* args){
    return newm_bool(newm_layout_is_locked(layout));
}

/*
 * Events, timers, programs
 */
static struct newm_value* function(const struct arguments* args, size_t index){
    return index < args->n && newm_type(args->at[index]) == NEWM_FUNCTION ? args->at[index] : NULL;
}

static struct newm_value* on(struct newm_layout* layout, const struct arguments* args){
    static const char* const events[] = { "window_open", "window_close", "window_focus", "window_title", "window_urgent", "fullscreen", "outputs", "lid", "lock", "unlock", "idle" };
    const char* name = string(args, 0);
    size_t i = 0, n = sizeof(events) / sizeof(events[0]);
    while(name && i < n && strcmp(events[i], name)) i++;
    if(!name || i == n) return fail(args, "Expected window_open, window_close, window_focus, window_title, window_urgent, fullscreen, outputs, lid, lock, unlock or idle");
    if(!function(args, 1)) return fail(args, "Expected a function");
    return newm_script_on(layout, name, function(args, 1));
}

static struct newm_value* add_timer(struct newm_layout* layout, const struct arguments* args, bool repeats){
    double seconds = number(args, 0, NAN);
    if(!(seconds >= 0.) || !function(args, 1)) return fail(args, "Expected seconds and a function");
    return newm_script_after(layout, seconds, repeats, function(args, 1));
}

static struct newm_value* after(struct newm_layout* layout, const struct arguments* args){ return add_timer(layout, args, false); }
static struct newm_value* every(struct newm_layout* layout, const struct arguments* args){ return add_timer(layout, args, true); }

static struct newm_value* cancel(struct newm_layout* layout, const struct arguments* args){
    return newm_bool(newm_script_cancel(number(args, 0, 0.)));
}

static struct newm_value* exec(struct newm_layout* layout, const struct arguments* args){
    if(!string(args, 0) || !function(args, 1)) return fail(args, "Expected a command and a function");
    if(!newm_script_exec(layout, string(args, 0), function(args, 1))) return fail(args, "Could not start it");
    return NULL;
}

/*
 * General
 */
static struct newm_value* set(struct newm_layout* layout, const struct arguments* args){
    if(!args->n || newm_type(args->at[0]) != NEWM_TABLE) return fail(args, "Expected options by name");
    newm_layout_set_options(layout, args->at[0]);
    return NULL;
}

static struct newm_value* inhibit_idle(struct newm_layout* layout, const struct arguments* args){
    newm_layout_inhibit_idle(layout, boolean(args, 0, true));
    return NULL;
}

static struct newm_value* update_config(struct newm_layout* layout, const struct arguments* args){
    newm_layout_update_config(layout, args->error);
    return NULL;
}

static struct newm_value* ensure_locked(struct newm_layout* layout, const struct arguments* args){
    if(!newm_layout_lock(layout, boolean(args, 0, true), boolean(args, 1, false))) return fail(args, "There is no lock screen");
    return NULL;
}

static struct newm_value* terminate(struct newm_layout* layout, const struct arguments* args){
    newm_layout_terminate(layout);
    return NULL;
}

static struct newm_value* launch_app(struct newm_layout* layout, const struct arguments* args){
    const char* command = string(args, 0);
    if(!command) return fail(args, "Expected a command");
    newm_layout_launch(layout, command);
    return NULL;
}

static struct newm_value* spawn(struct newm_layout* layout, const struct arguments* args){
    const char* command = string(args, 0);
    if(!command) return fail(args, "Expected a command");
    newm_spawn(command);
    return NULL;
}

static struct newm_value* emit(struct newm_layout* layout, const struct arguments* args){
    const char* name = string(args, 0);
    if(!name) return fail(args, "Expected the name of an event");
    return newm_bool(layout->ipc && newm_ipc_emit(layout->ipc, name, args->n > 1 ? newm_to_json(args->at[1]) : NULL));
}

static struct newm_value* press_binding(struct newm_layout* layout, const struct arguments* args){
    const char* keys = string(args, 0);
    if(newm_layout_is_locked(layout)) return fail(args, "The session is locked");
    if(!keys || !newm_keys_run(&layout->keys, keys)) return fail(args, "There is no such key binding");
    return NULL;
}

static struct newm_value* start_panel(struct newm_layout* layout, const struct arguments* args){
    const char* name = string(args, 0);
    if(!name || !newm_panels_request(name, string(args, 1))) return fail(args, "Expected lock, launcher, or bar, top_bar, bottom_bar and a command");
    return NULL;
}

static struct newm_value* open_virtual_output(struct newm_layout* layout, const struct arguments* args){
    const char* name = string(args, 0);
    if(!name) return fail(args, "Expected a name");
    wm_open_virtual_output(name);
    return NULL;
}

static struct newm_value* close_virtual_output(struct newm_layout* layout, const struct arguments* args){
    const char* name = string(args, 0);
    if(!name) return fail(args, "Expected a name");
    wm_close_virtual_output(name);
    return NULL;
}

/*
 * Viewpoint
 */
static struct newm_value* enter_launcher_overlay(struct newm_layout* layout, const struct arguments* args){
    if(newm_panels_available(NEWM_PANEL_LAUNCHER)) newm_overlay_enter(layout, newm_overlay_launcher(layout));
    else if(conf.launcher_action) newm_layout_run(conf.launcher_action);
    else return fail(args, "There is no launcher");
    return NULL;
}

static void reduce_overview(struct newm_layout* layout, struct newm_change* change, struct newm_state** initial, struct newm_state** final){
    *final = newm_state_copy(layout->state);
    const struct newm_view* focused = newm_view_find_focus(layout);
    uint64_t focus = focused ? focused->id : 0;
    int ws = newm_layout_active_workspace(layout)->handle;
    if(change->flag) newm_state_set_overview(*final, ws, !newm_state_workspace(*final, ws)->overview, focus);
    else newm_state_set_overview_all(*final, !newm_state_all_in_overview(*final), focus);
}

static struct newm_value* toggle_overview(struct newm_layout* layout, const struct arguments* args){
    newm_animate(layout, conf.anim_time, reduce_overview)->flag = boolean(args, 0, false);
    return NULL;
}

static struct newm_value* toggle_fullscreen(struct newm_layout* layout, const struct arguments* args){
    newm_layout_toggle_fullscreen(layout, args->n && args->at[0] ? newm_to_bool(args->at[0], false) : -1);
    return NULL;
}

static void reduce_basic(struct newm_layout* layout, struct newm_change* change, struct newm_state** initial, struct newm_state** final){
    if(!newm_state_workspace(layout->state, change->ws)) return;
    *final = newm_state_copy(layout->state);
    struct newm_ws_state* ws = newm_state_workspace(*final, change->ws);
    if(change->flag){
        ws->size = max(1., ws->size + change->i);
        const struct newm_view* focused = newm_view_find_focus(layout);
        if(focused) newm_state_look_at(*final, focused->id);
    }else{
        ws->i += change->i;
        ws->j += change->j;
    }
}

static struct newm_value* basic_move(struct newm_layout* layout, const struct arguments* args){
    struct newm_change* change = newm_animate(layout, conf.anim_time, reduce_basic);
    change->ws = newm_layout_active_workspace(layout)->handle;
    change->i = number(args, 0, 0.);
    change->j = number(args, 1, 0.);
    return NULL;
}

static struct newm_value* basic_scale(struct newm_layout* layout, const struct arguments* args){
    struct newm_change* change = newm_animate(layout, conf.anim_time, reduce_basic);
    change->ws = newm_layout_active_workspace(layout)->handle;
    change->i = number(args, 0, 0.);
    change->flag = true;
    return NULL;
}

/*
 * Focus
 */
static struct newm_value* focus_view(struct newm_layout* layout, const struct arguments* args){
    struct newm_view* view = get_view(layout, args, 0);
    if(!view) return fail(args, "Unknown view");
    newm_layout_focus_view(layout, view);
    return NULL;
}

static struct newm_value* move_in_stack(struct newm_layout* layout, const struct arguments* args){
    const struct newm_view* view = newm_view_focused(layout);
    const struct newm_view_state* s = view ? newm_state_view(layout->state, view->id) : NULL;
    if(!s || !s->is_tiled || s->stack_len < 2) return NULL;
    int delta = number(args, 0, 1.), next = ((s->stack_pos + delta) % s->stack_len + s->stack_len) % s->stack_len;
    for(size_t i=0; i<layout->state->n_views; i++){
        const struct newm_view_state* other = &layout->state->views[i];
        if(other->ws != s->ws || !other->is_tiled || other->stack_id != s->stack_id || other->stack_pos != next || other == s) continue;
        struct newm_view* target = newm_view_find(layout, other->id);
        if(target) newm_view_focus(target);
        break;
    }
    return NULL;
}

/* The window used last in this one */
static void go_to_unit(struct newm_layout* layout, const struct newm_unit* unit, struct newm_state** final){
    struct newm_view* view = unit ? newm_view_find(layout, unit->latest) : NULL;
    if(!view) return;
    *final = newm_state_copy(layout->state);
    newm_layout_show(view, *final, false);
}

static int compare_units(const void* a, const void* b){
    const struct newm_unit* x = *(const struct newm_unit* const*)a, *y = *(const struct newm_unit* const*)b;
    if(x->y0 != y->y0) return x->y0 < y->y0 ? -1 : 1;
    return (x->x0 > y->x0) - (x->x0 < y->x0);
}

/* The next one in this direction, or the first one if the focused window is in none */
static void move_by_unit(struct newm_layout* layout, int di, int dj, struct newm_state** final){
    struct newm_units units = newm_units_find(layout, layout->state, newm_layout_active_workspace(layout)->handle);
    const struct newm_view* view = newm_view_find_focus(layout);
    const struct newm_unit* this = view ? newm_units_of(&units, layout->state, view->id) : NULL;
    const struct newm_unit* next = this ? newm_units_next(&units, this, di, dj) : NULL;
    for(size_t i=0; i<units.n && !this; i++){
        const struct newm_unit* unit = &units.at[i];
        if(!next || compare_units(&unit, &next) < 0) next = unit;
    }
    go_to_unit(layout, next, final);
    newm_units_finish(&units);
}

/* Row by row. A window without a block is between the ones before and after it */
static void reduce_next_block(struct newm_layout* layout, struct newm_change* change, struct newm_state** initial, struct newm_state** final){
    int delta = change->i;
    struct newm_units units = newm_units_find(layout, layout->state, newm_layout_active_workspace(layout)->handle);
    const struct newm_view* view = newm_view_find_focus(layout);
    const struct newm_unit* this = view ? newm_units_of(&units, layout->state, view->id) : NULL;
    const struct newm_unit** blocks = malloc((units.n + 1) * sizeof(struct newm_unit*));
    if(!blocks) abort();
    int n = 0, at = 0;
    for(size_t i=0; i<units.n; i++){
        const struct newm_unit* unit = &units.at[i];
        if(!unit->block) continue;
        blocks[n++] = unit;
        if(this && compare_units(&unit, &this) < 0) at++;
    }
    if(n){
        qsort(blocks, n, sizeof(struct newm_unit*), compare_units);
        if(delta > 0 && (!this || !this->block)) delta--;
        go_to_unit(layout, blocks[((at + delta) % n + n) % n], final);
    }
    free(blocks);
    newm_units_finish(&units);
}

static struct newm_value* go_to_next_block(struct newm_layout* layout, const struct arguments* args){
    int delta = number(args, 0, 1.);
    if(delta) newm_animate(layout, conf.anim_time, reduce_next_block)->i = delta;
    return NULL;
}

/* Reduces the interval to what is visible of it if that is all there is on the screen */
static void clip(double* at, double* length, double visible_at, double visible_length){
    double start = max(*at, visible_at), end = min(*at + *length, visible_at + visible_length);
    if(*length <= visible_length || start >= end) return;
    *at = start;
    *length = end - start;
}

/* The focused one as long as there is more to see of it */
static struct newm_view* find_beside(struct newm_layout* layout, const struct newm_state* state, int di, int dj){
    struct newm_view* focused = newm_view_find_focus(layout);
    const struct newm_view_state* s = focused ? newm_state_view(state, focused->id) : NULL;
    struct newm_view_state from = { .ws = layout->workspaces[0].handle, .w = 1., .h = 1. };
    if(s) from = *s;

    /* Not completely visible, show all of it first */
    const struct newm_ws_state* ws = newm_state_workspace(state, from.ws);
    const struct newm_columns columns = newm_state_columns(ws, ws->size);
    struct newm_view* pinned = newm_view_find(layout, ws->pinned);
    if(pinned && pinned == focused){
        from.i = ws->pinned_right ? ws->i + columns.free : ws->i - ws->pinned_w;
        from.w = ws->pinned_w;
        from.j = ws->j;
        from.h = ws->size;
    }else if(s && ((di > 0 && from.i + from.w > ws->i + columns.free) || (di < 0 && from.i < ws->i) ||
            (dj > 0 && from.j + from.h > ws->j + ws->size) || (dj < 0 && from.j < ws->j))){
        return focused;
    }else if(s && s->is_tiled){
        clip(&from.i, &from.w, ws->i, columns.free);
        clip(&from.j, &from.h, ws->j, ws->size);
    }

    struct newm_view* best = NULL;
    double best_score = 1000.;
    for(size_t i=0; i<state->n_views; i++){
        const struct newm_view_state* to = &state->views[i];
        if(to->ws != from.ws || !to->is_tiled) continue;
        double score = newm_score(from.i, from.j, from.w, from.h, di, dj, to->i, to->j, to->w, to->h);
        struct newm_view* candidate = score < best_score ? newm_view_find(layout, to->id) : NULL;
        if(!candidate) continue;
        best = candidate;
        best_score = score;
    }
    /* It is at the end of the wall, wherever that is */
    if(!best && pinned != focused && di == (ws->pinned_right ? 1 : -1)) best = pinned;
    return best;
}

/* Like a swipe this does not change the zoom */
static void reduce_go(struct newm_layout* layout, struct newm_change* change, struct newm_state** initial, struct newm_state** final){
    if(newm_blocks_is_far(layout)){
        move_by_unit(layout, change->i, change->j, final);
        return;
    }
    const struct newm_view* focused = newm_view_find_focus(layout);
    struct newm_view* view = find_beside(layout, layout->state, change->i, change->j);
    if(!view) return;
    newm_view_focus(view);
    *final = newm_state_copy(layout->state);
    const struct newm_view_state* s = newm_state_view(*final, view->id);
    struct newm_ws_state* ws = newm_state_workspace(*final, s->ws);
    /* The next part of a window larger than the screen */
    double free = newm_state_columns(ws, ws->size).free;
    if(view == focused && s->w > free) ws->i += change->i * free;
    if(view == focused && s->h > ws->size) ws->j += change->j * ws->size;
    newm_state_look_at(*final, view->id);
}

static struct newm_value* move(struct newm_layout* layout, const struct arguments* args){
    int di = number(args, 0, 0.), dj = number(args, 1, 0.);
    if(!di && !dj) return NULL;
    /* At the end of the wall a running animation goes on */
    if(wl_list_empty(&layout->changes) && !newm_blocks_is_far(layout) && !find_beside(layout, newm_layout_target(layout), di, dj)) return NULL;
    struct newm_change* change = newm_animate(layout, conf.anim_time, reduce_go);
    change->i = di;
    change->j = dj;
    return NULL;
}

static struct newm_value* move_next_view(struct newm_layout* layout, const struct arguments* args){
    int delta = number(args, 0, 1.), ws = boolean(args, 1, true) ? newm_layout_active_workspace(layout)->handle : -1;
    struct newm_view** order = malloc((layout->n_views + 1) * sizeof(struct newm_view*)), *view;
    const struct newm_view* focused = newm_view_find_focus(layout);
    if(!order) abort();
    int n = 0, at = -1;
    wl_list_for_each(view, &layout->views, link){
        if(!is_shown(view, layout->state) || !is_on(layout, view, ws)) continue;
        if(view == focused) at = n;
        order[n++] = view;
    }
    if(n) newm_layout_go_to(layout, order[at < 0 ? 0 : ((at + delta) % n + n) % n]);
    free(order);
    return NULL;
}

static struct newm_workspace* next_workspace(struct newm_layout* layout, int handle, int delta){
    int n = layout->n_workspaces, at = newm_layout_workspace(layout, handle) - layout->workspaces;
    return &layout->workspaces[((at + delta) % n + n) % n];
}

static struct newm_value* move_workspace(struct newm_layout* layout, const struct arguments* args){
    const struct newm_workspace* ws = next_workspace(layout, newm_layout_active_workspace(layout)->handle, number(args, 0, 1.));
    struct newm_view* view = newm_view_find(layout, ws->focus_hint);
    if(view && is_shown(view, layout->state) && is_on(layout, view, ws->handle)){
        newm_layout_go_to(layout, view);
        return NULL;
    }
    wl_list_for_each(view, &layout->views, link){
        if(!is_shown(view, layout->state) || !is_on(layout, view, ws->handle)) continue;
        newm_layout_go_to(layout, view);
        break;
    }
    return NULL;
}

/*
 * Focused window
 */
static struct newm_value* close_focused_view(struct newm_layout* layout, const struct arguments* args){
    struct newm_view* view = args->n ? get_view(layout, args, 0) : newm_view_focused(layout);
    if(!view) return NULL;
    view->pending_close = true;
    newm_layout_request_frame();
    return NULL;
}

static void reduce_floating(struct newm_layout* layout, struct newm_change* change, struct newm_state** initial, struct newm_state** final){
    struct newm_view* view = newm_view_find_focus(layout);
    const struct newm_view_state* s = view && view->panel == NEWM_PANEL_NONE ? newm_state_view(layout->state, view->id) : NULL;
    if(!s || s->is_layer) return;
    *final = newm_state_copy(layout->state);
    if(s->is_tiled) newm_state_leave_fullscreen(*final, s->ws, false);
    newm_view_toggle_floating(view, *final);
    newm_state_settle(*final, s->ws);
    if(newm_view_is_tiled(view, *final)) newm_state_look_at(*final, view->id); // Possibly away from where it has been
    newm_state_validate_stacks(*final, s->ws, view->id);
}

static struct newm_value* toggle_focused_view_floating(struct newm_layout* layout, const struct arguments* args){
    newm_animate(layout, conf.anim_time, reduce_floating);
    return NULL;
}

static void reduce_change_workspace(struct newm_layout* layout, struct newm_change* change, struct newm_state** initial, struct newm_state** final){
    struct newm_view* view = newm_view_find_focus(layout);
    if(!view || !newm_view_is_tiled(view, layout->state)) return;
    int from = newm_state_view(layout->state, view->id)->ws;
    struct newm_workspace* to = next_workspace(layout, from, change->i);
    if(to->handle == from) return;
    /* In fullscreen it is possibly larger */
    struct newm_state* without = newm_state_copy(layout->state), *normal = newm_state_copy(layout->state);
    newm_state_leave_fullscreen(normal, from, false);
    const struct newm_view_state before = *newm_state_view(normal, view->id);
    newm_state_free(normal);
    newm_state_remove_view(without, view->id);
    newm_view_show_tiled(view, to, without, &before, initial, final);
    newm_state_free(without);
}

static struct newm_value* change_focused_view_workspace(struct newm_layout* layout, const struct arguments* args){
    newm_animate(layout, conf.anim_time, reduce_change_workspace)->i = number(args, 0, 1.);
    return NULL;
}

static void reduce_blocks(struct newm_layout* layout, struct newm_change* change, struct newm_state** initial, struct newm_state** final){
    struct newm_view* view = newm_view_find_focus(layout);
    if(!view || !newm_view_is_tiled(view, layout->state)) return;
    int ws = newm_state_view(layout->state, view->id)->ws;
    if(newm_state_workspace(layout->state, ws)->fullscreen) return;

    struct newm_state* state = newm_state_copy(layout->state);
    change->change_blocks(layout, change, state, view);
    newm_state_follow(state, layout->state, view->id);
    /* Empty rows and columns are gone only afterwards, look at where it ends up */
    newm_state_settle(state, ws);
    newm_state_look_at(state, view->id);
    newm_state_validate_stacks(state, ws, view->id);
    *final = state;
}

static void change_blocks(struct newm_layout* layout, int i, int j, void (*change_blocks)(struct newm_layout*, struct newm_change*, struct newm_state*, struct newm_view*)){
    struct newm_change* change = newm_animate(layout, conf.anim_time, reduce_blocks);
    change->change_blocks = change_blocks;
    change->i = i;
    change->j = j;
    /* Which window belongs to which block is not part of the state */
    change->always = true;
}

static struct newm_value* group_focused_view(struct newm_layout* layout, const struct arguments* args){
    change_blocks(layout, 0, 0, newm_block_group);
    return NULL;
}

static struct newm_value* dissolve_focused_block(struct newm_layout* layout, const struct arguments* args){
    change_blocks(layout, 0, 0, newm_block_dissolve);
    return NULL;
}

static struct newm_value* merge_focused_block(struct newm_layout* layout, const struct arguments* args){
    int di = number(args, 0, 0.), dj = number(args, 1, 0.);
    if(di || dj) change_blocks(layout, di, dj, newm_block_merge);
    return NULL;
}

static struct newm_value* change_block_text(struct newm_layout* layout, const struct arguments* args, bool color){
    const struct newm_view* view = newm_view_focused(layout);
    const char* text = string(args, 0);
    if(color && !text) return fail(args, "Expected a color");
    if(!view || !view->block) return NULL;
    char** target = color ? &view->block->color : &view->block->name;
    free(*target);
    *target = text ? strdup(text) : NULL;
    newm_blocks_update(layout);
    newm_layout_damage(layout);
    newm_layout_request_frame();
    return NULL;
}

static struct newm_value* name_block(struct newm_layout* layout, const struct arguments* args){ return change_block_text(layout, args, false); }
static struct newm_value* color_block(struct newm_layout* layout, const struct arguments* args){ return change_block_text(layout, args, true); }

/* Next to a single column: From a third to two thirds of the screen */
#define PINNED_MIN_W .5
#define PINNED_MAX_W 2.

static void reduce_move(struct newm_layout* layout, struct newm_change* change, struct newm_state** initial, struct newm_state** final){
    const struct newm_view* view = newm_view_find_focus(layout);
    bool pinned = view && newm_view_is_pinned(view, layout->state);
    if(!view || !(newm_view_is_tiled(view, layout->state) || (pinned && change->flag))) return;
    *final = newm_state_copy(layout->state);
    struct newm_view_state* s = newm_state_view(*final, view->id);
    if(pinned){
        struct newm_ws_state* ws = newm_state_workspace(*final, s->ws);
        ws->pinned_w = min(max(PINNED_MIN_W, floor(ws->pinned_w + change->i)), max(PINNED_MAX_W, ws->size - 1.));
        return;
    }
    if(change->flag){
        const struct newm_view_state before = *s;
        s->w += change->i;
        s->h += change->j;
        /* Getting smaller than a tile it grows in the other direction */
        if(s->w < 1.){
            s->w = 2.;
            s->i -= 1.;
        }
        if(s->h < 1.){
            s->h = 2.;
            s->j -= 1.;
        }
        newm_blocks_fit(layout, *final, view, &before);
    }else{
        s->i += change->i;
        s->j += change->j;
    }
    if(change->flag){
        newm_state_focus(*final, view->id);
    }else{
        newm_state_follow(*final, layout->state, view->id);
        newm_state_look_at(*final, view->id);
    }
    newm_state_validate_stacks(*final, s->ws, view->id);
}

static struct newm_value* move_focused_view(struct newm_layout* layout, const struct arguments* args){
    int di = number(args, 0, 0.), dj = number(args, 1, 0.);
    if(!di && !dj) return NULL;
    if(newm_blocks_is_far(layout)){
        change_blocks(layout, di, dj, newm_block_move);
    }else if(newm_blocks_any(layout)){
        change_blocks(layout, di, dj, newm_block_move_window);
    }else{
        struct newm_change* change = newm_animate(layout, conf.anim_time, reduce_move);
        change->i = di;
        change->j = dj;
    }
    return NULL;
}

static struct newm_value* resize_focused_view(struct newm_layout* layout, const struct arguments* args){
    if(newm_blocks_is_far(layout)) return merge_focused_block(layout, args);
    struct newm_change* change = newm_animate(layout, conf.anim_time, reduce_move);
    change->i = number(args, 0, 0.);
    change->j = number(args, 1, 0.);
    change->flag = true;
    return NULL;
}

static void reduce_arrange(struct newm_layout* layout, struct newm_change* change, struct newm_state** initial, struct newm_state** final){
    struct newm_state* state = newm_state_copy(layout->state);
    const struct newm_view* focused = newm_view_find_focus(layout);
    for(size_t n=0; n<newm_length(change->windows); n++){
        const struct newm_value* window = newm_at(change->windows, n);
        struct newm_view* view = newm_view_find(layout, newm_to_number(newm_get(window, "id"), 0.));
        struct newm_view_state* s = view ? newm_state_view(state, view->id) : NULL;
        if(!s || !is_window(view, state)) continue;

        int ws = newm_to_number(newm_get(window, "workspace"), s->ws);
        if(newm_view_is_pinned(view, state)){
            if(ws == s->ws && !newm_to_bool(newm_get(window, "tiled"), false)) continue;
            newm_state_unpin(state, s->ws);
        }
        if(newm_state_workspace(state, ws)) newm_state_move_view(state, view->id, ws);
        s = newm_state_view(state, view->id);
        if(newm_to_bool(newm_get(window, "tiled"), s->is_tiled) != s->is_tiled) newm_view_toggle_floating(view, state);
        if(s->hidden) continue;
        double* i = s->is_tiled ? &s->i : &s->float_i, *j = s->is_tiled ? &s->j : &s->float_j;
        double* w = s->is_tiled ? &s->w : &s->float_w, *h = s->is_tiled ? &s->h : &s->float_h;
        *i = newm_to_number(newm_get(window, "i"), *i);
        *j = newm_to_number(newm_get(window, "j"), *j);
        *w = max(1., rint(newm_to_number(newm_get(window, "w"), *w)));
        *h = max(1., rint(newm_to_number(newm_get(window, "h"), *h)));
        if(!s->is_tiled) continue;
        *i = rint(*i);
        *j = rint(*j);
    }
    for(size_t n=0; n<state->n_workspaces; n++){
        int ws = state->workspaces[n].handle;
        newm_state_settle(state, ws);
        const struct newm_view_state* s = focused ? newm_state_view(state, focused->id) : NULL, *before = s ? newm_state_view(layout->state, focused->id) : NULL;
        if(s && s->is_tiled && s->ws == ws){
            if(s->w > before->w || s->h > before->h) newm_state_focus(state, focused->id);
            else newm_state_look_at(state, focused->id);
        }
        newm_state_validate_stacks(state, ws, focused ? focused->id : 0);
    }
    *final = state;
}

static struct newm_value* arrange(struct newm_layout* layout, const struct arguments* args){
    if(!args->n || newm_type(args->at[0]) != NEWM_LIST) return fail(args, "Expected a list of windows");
    newm_animate(layout, conf.anim_time, reduce_arrange)->windows = newm_ref(args->at[0]);
    return NULL;
}

static void reduce_swallow(struct newm_layout* layout, struct newm_change* change, struct newm_state** initial, struct newm_state** final){
    struct newm_view* view = newm_view_find_focus(layout);
    if(!view || !(newm_view_is_tiled(view, layout->state) || newm_view_is_float(view, layout->state))) return;
    struct newm_view* by = newm_view_find_swallower(view);
    const struct newm_view_state* by_state = by ? newm_state_view(layout->state, by->id) : NULL;
    if(!by_state) return;

    *final = newm_state_copy(layout->state);
    newm_state_focus(*final, by->id);
    struct newm_view_state* s = newm_state_view(*final, view->id);
    s->swallowed = by->id;
    if(s->is_tiled){
        s->i = by_state->i;
        s->j = by_state->j;
        s->w = by_state->w;
        s->h = by_state->h;
    }
    newm_state_constrain_all(*final);
    newm_focus_update(layout, by, *final);
    newm_view_focus(by);
}

static struct newm_value* swallow_focused_view(struct newm_layout* layout, const struct arguments* args){
    newm_animate(layout, conf.anim_time, reduce_swallow);
    return NULL;
}

static void reduce_pin(struct newm_layout* layout, struct newm_change* change, struct newm_state** initial, struct newm_state** final){
    struct newm_view* view = newm_view_find_focus(layout);
    if(!view || !is_window(view, layout->state)) return;
    struct newm_state* state = newm_state_copy(layout->state);
    int handle = newm_state_view(state, view->id)->ws;
    struct newm_ws_state* ws = newm_state_workspace(state, handle);
    bool unpin = ws->pinned == view->id && ws->pinned_right == change->flag;
    struct newm_view* before = newm_view_find(layout, ws->pinned);
    bool overview = newm_state_suspend_overview(state, handle);
    newm_state_leave_fullscreen(state, handle, false);

    if(unpin){
        newm_state_unpin(state, handle);
    }else if(newm_view_is_float(view, state)){
        const struct newm_view_state floating = *newm_state_view(state, view->id);
        newm_view_toggle_floating(view, state);
        newm_state_pin(state, view->id, change->flag);
        ws->pinned_floats = true;
        struct newm_view_state* s = newm_state_view(state, view->id);
        s->float_i = floating.float_i;
        s->float_j = floating.float_j;
        s->float_w = floating.float_w;
        s->float_h = floating.float_h;
    }else{
        newm_state_pin(state, view->id, change->flag);
    }
    if(before && ws->pinned != before->id){
        newm_view_validate_decorations(before, newm_view_is_float(before, state));
        newm_blocks_return(layout, state, before);
    }
    newm_state_constrain(state, handle);
    if(overview) newm_state_resume_overview(state, handle);
    else newm_state_look_at(state, view->id);
    *final = state;
}

static struct newm_value* pin_focused_view(struct newm_layout* layout, const struct arguments* args){
    const char* side = string(args, 0);
    bool right = side && !strcmp(side, "right");
    if(!side || !(right || !strcmp(side, "left"))) return fail(args, "Expected left or right");
    newm_animate(layout, conf.anim_time, reduce_pin)->flag = right;
    return NULL;
}

/*
 * Marks, scratchpad, jump
 */

/* The one given, or the one with the focus */
static struct newm_view* get_window(struct newm_layout* layout, const struct arguments* args, size_t index){
    bool given = index < args->n && args->at[index];
    struct newm_view* view = given ? get_view(layout, args, index) : newm_view_find_focus(layout);
    if(view && is_window(view, layout->state)) return view;
    fail(args, given ? "Unknown window" : "There is no focused window");
    return NULL;
}

static struct newm_value* set_mark(struct newm_layout* layout, const struct arguments* args, bool toggle){
    const char* name = string(args, 0);
    if(!name || !*name) return fail(args, "Expected a name");
    struct newm_view* view = get_window(layout, args, 1);
    if(!view) return NULL;
    if(toggle && newm_marks_find(layout, name) == view) newm_marks_remove(layout, name);
    else newm_marks_add(view, name);
    return NULL;
}

static struct newm_value* mark(struct newm_layout* layout, const struct arguments* args){ return set_mark(layout, args, false); }
static struct newm_value* toggle_mark(struct newm_layout* layout, const struct arguments* args){ return set_mark(layout, args, true); }

static struct newm_value* unmark(struct newm_layout* layout, const struct arguments* args){
    const char* name = string(args, 0);
    if(name && *name) return newm_marks_remove(layout, name) ? NULL : fail(args, "There is no such mark");
    struct newm_view* view = get_window(layout, args, 1);
    if(!view || wl_list_empty(&view->marks)) return NULL;
    newm_marks_clear(view);
    wm_ipc_window_event(view->wm_view, "mark");
    return NULL;
}

static struct newm_value* focus_mark(struct newm_layout* layout, const struct arguments* args){
    const char* name = string(args, 0);
    struct newm_view* view = name ? newm_marks_find(layout, name) : NULL;
    if(!view) return fail(args, "There is no such mark");
    newm_layout_go_to(layout, view);
    return NULL;
}

static struct newm_value* move_to_scratchpad(struct newm_layout* layout, const struct arguments* args){
    struct newm_view* view = get_window(layout, args, 0);
    if(view) newm_scratchpad_move(view);
    return NULL;
}

static struct newm_value* toggle_scratchpad(struct newm_layout* layout, const struct arguments* args){
    if(wl_list_empty(&layout->scratchpad)) return fail(args, "The scratchpad is empty");
    struct newm_view* view = args->n && args->at[0] ? get_view(layout, args, 0) : NULL;
    if(args->n && args->at[0] && !(view && newm_scratchpad_contains(view))) return fail(args, "It is not in the scratchpad");
    newm_scratchpad_toggle(layout, view);
    return NULL;
}

/* On the screen right now, at least a part of it */
static bool is_displayed(const struct newm_view* view, const struct newm_state* state){
    if(!is_shown(view, state)) return false;
    const struct newm_workspace* ws = newm_layout_workspace(view->layout, newm_state_view(state, view->id)->ws);
    const struct newm_box* box = &view->down.logical_box, area = ws ? newm_tiles_area(ws, newm_state_workspace(state, ws->handle)) : (struct newm_box){ 0 };
    if(newm_view_is_pinned(view, state)) return box->w > 0.;
    return box->x + box->w > area.x + 1. && box->x < area.x + area.w - 1. && box->y + box->h > area.y + 1. && box->y < area.y + area.h - 1.;
}

static bool is_on_wall(const struct newm_view* view, const struct newm_state* state){
    return newm_view_is_tiled(view, state) || newm_view_is_pinned(view, state);
}

static bool is_shown_float(const struct newm_view* view, const struct newm_state* state){
    return is_shown(view, state) && newm_view_is_float(view, state);
}

static bool is_in_scratchpad(const struct newm_view* view, const struct newm_state* state){
    return newm_scratchpad_contains(view);
}

static filter_t find_filter(const char* name){
    static const struct { const char* name; filter_t filter; } filters[] = {
        { "all", is_shown }, { "tiled", is_on_wall }, { "floating", is_shown_float }, { "scratchpad", is_in_scratchpad }
    };
    for(size_t i=0; i<sizeof(filters) / sizeof(filters[0]); i++) if(!strcmp(filters[i].name, name)) return filters[i].filter;
    return NULL;
}

struct candidate {
    uint64_t id;
    int ws;
    double i, j;
};

/* Labels are in reading order */
static int compare_candidates(const void* a, const void* b){
    const struct candidate* x = a, *y = b;
    if(x->ws != y->ws) return x->ws < y->ws ? -1 : 1;
    if(x->j != y->j) return x->j < y->j ? -1 : 1;
    if(x->i != y->i) return x->i < y->i ? -1 : 1;
    return (x->id > y->id) - (x->id < y->id);
}

static void add_candidate(struct candidate* candidates, size_t* n, const struct newm_view* view, const struct newm_state* state){
    const struct newm_view_state* s = newm_state_view(state, view->id);
    bool floating = newm_view_is_float(view, state);
    candidates[(*n)++] = (struct candidate){ view->id, s->ws, floating ? s->float_i : s->i, floating ? s->float_j : s->j };
}

static struct newm_value* jump(struct newm_layout* layout, const struct arguments* args){
    struct newm_value* which = args->n ? args->at[0] : NULL;
    const char* name = newm_to_string(which, NULL);
    bool given = newm_type(which) == NEWM_LIST;
    filter_t filter = !which || (name && !*name) ? is_displayed : name ? find_filter(name) : NULL;
    if(!given && !filter) return fail(args, "Expected all, tiled, floating, scratchpad or a list of windows");
    int ws = boolean(args, 1, true) ? -1 : newm_layout_active_workspace(layout)->handle;

    struct candidate* candidates = malloc((given ? newm_length(which) : layout->n_views) * sizeof(struct candidate) + 1);
    if(!candidates) abort();
    size_t n = 0;
    struct newm_view* view;
    if(given){
        const struct arguments windows = { newm_length(which), which->list.items, args->error };
        for(size_t i=0; i<windows.n; i++){
            view = get_view(layout, &windows, i);
            if(view && is_window(view, layout->state) && is_on(layout, view, ws)) add_candidate(candidates, &n, view, layout->state);
        }
    }else{
        wl_list_for_each(view, &layout->views, link) if(filter(view, layout->state) && is_on(layout, view, ws)) add_candidate(candidates, &n, view, layout->state);
    }
    qsort(candidates, n, sizeof(struct candidate), compare_candidates);

    if(n == 1){
        newm_layout_go_to(layout, newm_view_find(layout, candidates[0].id));
    }else if(n){
        uint64_t* ids = malloc(n * sizeof(uint64_t));
        if(!ids) abort();
        for(size_t i=0; i<n; i++) ids[i] = candidates[i].id;
        newm_overlay_enter(layout, newm_overlay_jump(layout, newm_jump_create(ids, n, filter != is_displayed)));
        free(ids);
    }
    free(candidates);
    return n ? NULL : fail(args, "There is no such window");
}

/*
 * By name
 */
static const struct {
    const char* name;
    struct newm_value* (*run)(struct newm_layout* layout, const struct arguments* args);
} actions[] = {
    { "after", after },
    { "arrange", arrange },
    { "basic_move", basic_move },
    { "basic_scale", basic_scale },
    { "cancel", cancel },
    { "change_focused_view_workspace", change_focused_view_workspace },
    { "close_focused_view", close_focused_view },
    { "close_view", close_focused_view },
    { "close_virtual_output", close_virtual_output },
    { "color_block", color_block },
    { "dissolve_focused_block", dissolve_focused_block },
    { "emit", emit },
    { "ensure_locked", ensure_locked },
    { "enter_launcher_overlay", enter_launcher_overlay },
    { "every", every },
    { "exec", exec },
    { "find_focused_view", find_focused_view },
    { "floats", floats },
    { "focus_mark", focus_mark },
    { "focus_view", focus_view },
    { "get_active_workspace", get_active_workspace },
    { "go_to_next_block", go_to_next_block },
    { "group_focused_view", group_focused_view },
    { "inhibit_idle", inhibit_idle },
    { "is_locked", is_locked },
    { "jump", jump },
    { "launch_app", launch_app },
    { "mark", mark },
    { "merge_focused_block", merge_focused_block },
    { "move", move },
    { "move_focused_view", move_focused_view },
    { "move_in_stack", move_in_stack },
    { "move_next_view", move_next_view },
    { "move_to_scratchpad", move_to_scratchpad },
    { "move_workspace", move_workspace },
    { "name_block", name_block },
    { "on", on },
    { "open_virtual_output", open_virtual_output },
    { "outputs", outputs },
    { "panels", panels },
    { "pin_focused_view", pin_focused_view },
    { "press_binding", press_binding },
    { "resize_focused_view", resize_focused_view },
    { "set", set },
    { "spawn", spawn },
    { "start_panel", start_panel },
    { "swallow_focused_view", swallow_focused_view },
    { "terminate", terminate },
    { "tiles", tiles },
    { "toggle_focused_view_floating", toggle_focused_view_floating },
    { "toggle_fullscreen", toggle_fullscreen },
    { "toggle_mark", toggle_mark },
    { "toggle_overview", toggle_overview },
    { "toggle_scratchpad", toggle_scratchpad },
    { "unmark", unmark },
    { "update_config", update_config },
    { "views", views },
    { "workspaces", workspaces }
};

#define N_ACTIONS (sizeof(actions) / sizeof(actions[0]))

static int compare_name(const void* name, const void* action){
    return strcmp(name, *(const char* const*)action);
}

static size_t find_action(const char* name){
    const char* const* found = bsearch(name, actions, N_ACTIONS, sizeof(actions[0]), compare_name);
    return found ? (size_t)((const char*)found - (const char*)actions) / sizeof(actions[0]) : N_ACTIONS;
}

bool newm_has_action(const char* name){
    return find_action(name) < N_ACTIONS || newm_helper_exists(name);
}

struct newm_value* newm_action(const char* name, size_t argc, struct newm_value* const* argv, char** error){
    if(newm_helper_exists(name)) return newm_helper_action(name, argc, argv);
    struct arguments args = { argc, argv, error };
    size_t action = find_action(name);
    if(action == N_ACTIONS) return fail(&args, "Unknown action");
    bool while_loading = actions[action].run == on || actions[action].run == after || actions[action].run == every || actions[action].run == cancel || actions[action].run == outputs;
    if(!newm || !(newm->ready || while_loading)) return fail(&args, "Only possible while newm is running, e.g. in a key binding or on_startup");
    return actions[action].run(newm, &args);
}

/* newmctl: A name is one even if it looks like a number */
bool newm_action_takes_name(const char* name){
    static const char* const names[] = { "focus_mark", "mark", "name_block", "toggle_mark", "unmark" };
    for(size_t i=0; i<sizeof(names) / sizeof(names[0]); i++) if(!strcmp(names[i], name)) return true;
    return false;
}
