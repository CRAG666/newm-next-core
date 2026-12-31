#include <errno.h>
#include <json.h>
#include <math.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#include <wlr/util/log.h>

#include "wm/wm.h"
#include "wm/wm_ipc.h"
#include "wm/wm_layout.h"
#include "wm/wm_output.h"
#include "wm/wm_server.h"
#include "wm/wm_view.h"

#include "layout.h"
#include "minmax.h"

#define MIN_DURATION .1
#define FRAME_TIMEOUT 1. // An animation nobody is looking at (all outputs are off) has to end as well
#define PRESUSPEND 5. // Seconds before
#define MAX_IDLE_DELAY 1e9 // ms, for the timer
#define FADE_IN_DELAY 500 // ms
#define MIN_SHARED_AREA .1
#define LOCKED_OPACITY .5
#define LOCK_RESTART_INTERVAL 5. // Seconds

struct newm_layout* newm;

double newm_now(void){
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    return now.tv_sec + now.tv_nsec / 1e9;
}

void newm_spawn(const char* command){
    pid_t pid = fork();
    if(pid < 0){
        wlr_log_errno(WLR_ERROR, "Could not start %s", command);
        return;
    }
    if(pid == 0){
        setsid();
        /* Not our child, there is nobody to wait for it */
        if(fork() == 0){
            execl("/bin/sh", "/bin/sh", "-c", command, (char*)NULL);
            _exit(127);
        }
        _exit(0);
    }
    while(waitpid(pid, NULL, 0) < 0 && errno == EINTR);
}

/*
 * Outputs and workspaces
 */
struct newm_output* newm_layout_output(struct newm_layout* layout, int key){
    for(size_t i=0; key >= 0 && i<layout->n_outputs; i++) if(layout->outputs[i].key == key) return &layout->outputs[i];
    return NULL;
}

struct newm_workspace* newm_layout_workspace(struct newm_layout* layout, int handle){
    for(size_t i=0; i<layout->n_workspaces; i++) if(layout->workspaces[i].handle == handle) return &layout->workspaces[i];
    return NULL;
}

struct newm_workspace* newm_layout_workspace_at(struct newm_layout* layout, double x, double y){
    for(size_t i=0; i<layout->n_workspaces; i++){
        struct newm_workspace* ws = &layout->workspaces[i];
        if(ws->x <= x && x < ws->x + ws->width && ws->y <= y && y < ws->y + ws->height) return ws;
    }
    return NULL;
}

double newm_layout_scale(struct newm_layout* layout, const struct newm_workspace* ws){
    for(size_t i=0; i<layout->n_outputs; i++){
        const struct newm_output* output = &layout->outputs[i];
        if(newm_layout_workspace_at(layout, output->x, output->y) == ws) return output->scale;
    }
    return 1.;
}

struct newm_workspace* newm_layout_active_workspace(struct newm_layout* layout){
    struct newm_workspace* ws = newm_layout_workspace(layout, layout->focused_workspace);
    if(!ws) ws = newm_layout_workspace(layout, layout->active_workspace);
    return ws ? ws : &layout->workspaces[0];
}

void newm_layout_update_active_workspace(struct newm_layout* layout){
    const struct newm_workspace* ws = newm_layout_workspace_at(layout, layout->cursor_x, layout->cursor_y);
    if(!ws || ws->handle == layout->active_workspace) return;
    layout->active_workspace = ws->handle;
    layout->focused_workspace = -1;
    if(layout->ipc) newm_ipc_changed(layout->ipc);
}

static bool swallow(struct newm_workspace* a, const struct newm_workspace* b){
    if(a->x + a->width <= b->x || a->y + a->height <= b->y || a->x >= b->x + b->width || a->y >= b->y + b->height) return false;
    int x1 = max(a->x + a->width, b->x + b->width), y1 = max(a->y + a->height, b->y + b->height);
    a->x = min(a->x, b->x);
    a->y = min(a->y, b->y);
    a->width = x1 - a->x;
    a->height = y1 - a->y;
    a->prevent_anim |= b->prevent_anim;
    return true;
}

static double shared_area(const struct newm_workspace* a, const struct newm_workspace* b){
    double w = min(a->x + a->width, b->x + b->width) - max(a->x, b->x), h = min(a->y + a->height, b->y + b->height) - max(a->y, b->y);
    return w > 0. && h > 0. ? w * h / ((double)a->width * a->height) : 0.;
}

static bool prevents_anim(const struct newm_output* output){
    return !newm_to_bool(newm_get(newm_config_output(output->name, output->description), "anim"), true);
}

static void sync_workspaces(struct newm_layout* layout, struct newm_state* state){
    if(!state) return;
    const struct newm_view* focused = newm_view_find_focus(layout);
    for(size_t i=0; i<layout->n_workspaces; i++){
        const struct newm_workspace* ws = &layout->workspaces[i];
        struct newm_ws_state* s = newm_state_workspace(state, ws->handle);
        if(!s) s = newm_state_add_workspace(state, ws->handle);
        s->width = ws->width;
        s->height = ws->height;
    }
    size_t before = state->n_workspaces;
    for(size_t i=0; i<state->n_workspaces && state->n_workspaces > 1;){
        if(newm_layout_workspace(layout, state->workspaces[i].handle)) i++;
        else newm_state_remove_workspace(state, state->workspaces[i].handle);
    }
    if(state->n_workspaces < before && focused) newm_state_look_at(state, focused->id);
    for(size_t i=0; i<state->n_workspaces; i++) newm_state_validate_stacks(state, state->workspaces[i].handle, 0);
}

/* An overview is only a glance: Videos would not return to fullscreen by themselves */
static void tell_fullscreen(struct newm_layout* layout, const struct newm_state* state){
    if(!conf.view_send_fullscreen) return;
    struct newm_view* view;
    wl_list_for_each(view, &layout->views, link){
        const struct newm_view_state* s = newm_state_view(state, view->id);
        if(!s || s->is_layer) continue;
        const struct newm_ws_state* ws = newm_state_workspace(state, s->ws);
        bool fullscreen = (s->is_tiled || ws->before_overview.fullscreen == view->id) && (ws->fullscreen || ws->before_overview.fullscreen);
        if(fullscreen == view->told_fullscreen) continue;
        view->told_fullscreen = fullscreen;
        view->pending_fullscreen = fullscreen;
    }
}

static void setup_workspaces(struct newm_layout* layout){
    size_t n = layout->n_outputs;
    struct newm_workspace* workspaces = calloc(n, sizeof(struct newm_workspace));
    if(!workspaces) abort();
    for(size_t i=0; i<n; i++){
        const struct newm_output* o = &layout->outputs[i];
        workspaces[i] = (struct newm_workspace){ .handle = -1, .x = o->x, .y = o->y, .width = o->width, .height = o->height, .prevent_anim = prevents_anim(o) };
    }

    /* Outputs overlapping each other share one. Getting larger, it possibly overlaps with one checked before */
    for(size_t i=0; i<n; i++){
        for(size_t j=i+1; j<n;){
            if(!swallow(&workspaces[i], &workspaces[j])){
                j++;
                continue;
            }
            workspaces[j] = workspaces[--n];
            j = i + 1;
        }
    }

    /* Keep those which stay about where they have been */
    for(size_t i=0; i<layout->n_workspaces; i++){
        const struct newm_workspace* before = &layout->workspaces[i];
        struct newm_workspace* best = NULL;
        double best_area = MIN_SHARED_AREA;
        for(size_t j=0; j<n; j++){
            double area = workspaces[j].handle < 0 ? shared_area(before, &workspaces[j]) : 0.;
            if(area <= best_area) continue;
            best = &workspaces[j];
            best_area = area;
        }
        if(!best) continue;
        best->handle = before->handle;
        best->focus_hint = before->focus_hint;
        best->focus_before_layer = before->focus_before_layer;
    }

    free(layout->workspaces);
    layout->workspaces = workspaces;
    layout->n_workspaces = n;
    for(size_t i=0; i<n; i++){
        if(workspaces[i].handle >= 0) continue;
        int handle = 0;
        while(newm_layout_workspace(layout, handle)) handle++;
        workspaces[i].handle = handle;
    }

    sync_workspaces(layout, layout->state);
    if(layout->change) sync_workspaces(layout, layout->change->final);
    struct newm_change* change;
    wl_list_for_each(change, &layout->changes, link) sync_workspaces(layout, change->state);
    tell_fullscreen(layout, newm_layout_target(layout));
    if(!newm_layout_workspace(layout, layout->active_workspace)) layout->active_workspace = workspaces[0].handle;
    newm_layout_update_active_workspace(layout);
}

static void free_outputs(struct newm_layout* layout){
    for(size_t i=0; i<layout->n_outputs; i++){
        free(layout->outputs[i].name);
        free(layout->outputs[i].description);
    }
    free(layout->outputs);
    layout->outputs = NULL;
    layout->n_outputs = 0;
}

static bool is_same_output(const struct newm_output* a, const struct newm_output* b){
    return a->scale == b->scale && a->x == b->x && a->y == b->y && a->width == b->width && a->height == b->height &&
        !strcmp(a->name, b->name) && !strcmp(a->description, b->description);
}

void newm_layout_change(struct newm_layout* layout, struct wm_layout* wm_layout){
    if(layout->overlay && newm_overlay_waits(layout->overlay)) newm_overlay_exit(layout);
    struct newm_layout previous = { .outputs = layout->outputs, .n_outputs = layout->n_outputs };
    layout->n_outputs = 0;
    layout->outputs = calloc(wl_list_length(&wm_layout->wm_outputs) + 1, sizeof(struct newm_output));
    if(!layout->outputs) abort();
    struct wm_output* output;
    wl_list_for_each(output, &wm_layout->wm_outputs, link){
        struct newm_output* o = &layout->outputs[layout->n_outputs++];
        *o = (struct newm_output){ .name = strdup(output->wlr_output->name), .description = strdup(output->description), .key = output->key, .scale = output->wlr_output->scale, .x = output->layout_x, .y = output->layout_y };
        wlr_output_effective_resolution(output->wlr_output, &o->width, &o->height);
    }

    /* Not if it is configured the same way again */
    bool same = layout->n_outputs == previous.n_outputs;
    for(size_t i=0; i<layout->n_outputs && same; i++) same = is_same_output(&layout->outputs[i], &previous.outputs[i]);
    free_outputs(&previous);
    if(!same) newm_script_tell(layout, "outputs", NULL);

    /* Decorations are bound to outputs which are possibly gone */
    struct newm_view* view;
    wl_list_for_each(view, &layout->views, link) newm_view_destroy_decorations(view);
    newm_widgets_destroy(&layout->static_widgets);
    newm_widgets_destroy(&layout->borders);

    /* Everything stays where it is until there is one again */
    if(layout->n_outputs) setup_workspaces(layout);
    if(layout->ready) newm_widgets_setup(layout);
    wl_list_for_each(view, &layout->views, link) if(view->mapped) newm_view_validate_decorations(view, -1);
    newm_layout_damage(layout);
}

/*
 * State
 */
void newm_layout_request_frame(void){
    wm_server_set_constant_damage_mode(get_wm()->server, 2);
}

void newm_layout_damage(struct newm_layout* layout){
    layout->lock_damaged = true;
    layout->workspaces_changed = true;
    struct newm_view* view;
    wl_list_for_each(view, &layout->views, link) view->damaged = true;
    struct newm_widget* widget;
    wl_list_for_each(widget, &layout->widgets, link) widget->damaged = true;
    newm_focus_damage(layout);
}

void newm_layout_set_state(struct newm_layout* layout, struct newm_state* state){
    if(state != layout->state) newm_state_free(layout->state);
    layout->state = state;
    newm_layout_damage(layout);
    newm_layout_request_frame();
}

struct newm_state* newm_layout_target(struct newm_layout* layout){
    return layout->change && layout->change->final ? layout->change->final : layout->state;
}

bool newm_layout_is_locked(struct newm_layout* layout){
    return layout->lock_perc != 0. || wm_is_session_locked();
}

static bool first_given(int specific, int general, bool fallback){
    if(specific >= 0) return specific;
    return general >= 0 ? general : fallback;
}

static void validate_bars(struct newm_layout* layout, struct newm_state* state){
    bool top_normal = first_given(conf.top_bar_visible_normal, conf.bar_visible_normal, true);
    bool top_fullscreen = first_given(conf.top_bar_visible_fullscreen, conf.bar_visible_fullscreen, false);
    bool bottom_normal = first_given(conf.bottom_bar_visible_normal, conf.bar_visible_normal, true);
    bool bottom_fullscreen = first_given(conf.bottom_bar_visible_fullscreen, conf.bar_visible_fullscreen, false);
    bool any = top_normal || top_fullscreen || bottom_normal || bottom_fullscreen;

    for(size_t i=0; i<state->n_workspaces; i++){
        struct newm_ws_state* ws = &state->workspaces[i];
        ws->top_excluded = ws->bottom_excluded = 0.;
        if(!any) continue;

        double top_height = 0., bottom_height = 0.;
        struct newm_view* view;
        wl_list_for_each(view, &layout->views, link){
            if(view->panel != NEWM_PANEL_BAR && view->panel != NEWM_PANEL_TOP_BAR && view->panel != NEWM_PANEL_BOTTOM_BAR) continue;
            const struct newm_view_state* s = newm_state_view(state, view->id);
            if(!s || s->ws != ws->handle) continue;
            struct newm_down down;
            newm_view_reduce(view, state, &down);
            const struct newm_output* output = newm_layout_output(layout, down.fixed_output);
            bool top = view->panel == NEWM_PANEL_TOP_BAR || (view->panel == NEWM_PANEL_BAR && down.box.y - (output ? output->y : 0) <= 1.);
            if(top) top_height = down.box.h;
            else bottom_height = down.box.h;
        }
        if(conf.top_bar_native) top_height = conf.top_bar_height;
        if(conf.bottom_bar_native) bottom_height = conf.bottom_bar_height;

        bool top_visible = ws->fullscreen ? top_fullscreen : top_normal, bottom_visible = ws->fullscreen ? bottom_fullscreen : bottom_normal;
        ws->top_excluded = top_visible ? top_height : 0.;
        ws->bottom_excluded = bottom_visible ? bottom_height : 0.;
        ws->top_bar_dy = top_visible || ws->overview;
        ws->bottom_bar_dy = bottom_visible || ws->overview;
    }
}

void newm_layout_validate(struct newm_layout* layout, struct newm_state* state){
    newm_blocks_validate(layout, state);
    newm_state_constrain_all(state);
    newm_state_validate_fullscreen(state);
    for(size_t i=0; i<state->n_workspaces; i++) newm_state_validate_stacks(state, state->workspaces[i].handle, 0);
    validate_bars(layout, state);
}

/*
 * Animations: One after the other, a new one takes over from where the current one is. Waiting for overlays, unless they are
 * known to be safe
 */
struct newm_change* newm_animate(struct newm_layout* layout, double duration,
        void (*reduce)(struct newm_layout*, struct newm_change*, struct newm_state**, struct newm_state**)){
    struct newm_change* change = calloc(1, sizeof(struct newm_change));
    if(!change) abort();
    change->reduce = reduce;
    change->duration = max(MIN_DURATION, duration);
    wl_list_insert(layout->changes.prev, &change->link);
    newm_layout_schedule_tick(layout, 0.);
    return change;
}

/* Windows have come and gone since the state has been created */
static void reduce_given(struct newm_layout* layout, struct newm_change* change, struct newm_state** initial, struct newm_state** final){
    struct newm_state* state = change->state;
    change->state = NULL;
    for(size_t i=state->n_views; i>0; i--) if(!newm_state_view(layout->state, state->views[i - 1].id)) newm_state_remove_view(state, state->views[i - 1].id);
    for(size_t i=0; i<layout->state->n_views; i++) if(!newm_state_view(state, layout->state->views[i].id)) newm_state_set_view(state, &layout->state->views[i]);
    *final = state;
}

struct newm_change* newm_animate_to(struct newm_layout* layout, struct newm_state* state, double duration, void (*then)(struct newm_layout*)){
    struct newm_change* change = newm_animate(layout, duration, reduce_given);
    change->state = state;
    change->then = then;
    change->overlay_safe = true;
    return change;
}

static void free_change(struct newm_change* change){
    newm_state_free(change->state);
    newm_state_free(change->final);
    newm_unref(change->windows);
    free(change);
}

static void flush_animations(struct newm_layout* layout){
    newm_anim_flush(&layout->lock_anim);
    struct newm_view* view;
    wl_list_for_each(view, &layout->views, link) newm_anim_flush(&view->anim);
    struct newm_widget* widget;
    wl_list_for_each(widget, &layout->widgets, link) newm_anim_flush(&widget->anim);
    newm_layout_damage(layout);
}

/* If it is interrupted, what is displayed is still on its way */
static void finish_change(struct newm_layout* layout, bool interrupted){
    struct newm_change* change = layout->change;
    layout->change = NULL;
    if(change->final){
        newm_layout_set_state(layout, change->final);
        change->final = NULL;
    }
    if(!interrupted) flush_animations(layout);
    if(change->then) change->then(layout);
    free_change(change);
}

static void start_change(struct newm_layout* layout, struct newm_change* change, bool interrupts){
    struct newm_view* focused_before = newm_view_find_focus(layout);
    const struct newm_view_state* before = focused_before ? newm_state_view(layout->state, focused_before->id) : NULL;
    int ws_before = before ? before->ws : -1;

    struct newm_state* initial = NULL;
    layout->change = change;
    change->reduce(layout, change, &initial, &change->final);
    change->started = newm_now();
    if(initial) newm_layout_set_state(layout, initial);
    if(interrupts && !change->final) change->final = newm_state_copy(layout->state);
    if(!change->final) return;

    newm_layout_validate(layout, change->final);
    tell_fullscreen(layout, change->final);
    const struct newm_state* from = layout->state, *to = change->final;
    if(!interrupts && !change->always && newm_state_equal(from, to)){
        newm_state_free(change->final);
        change->final = NULL;
        return;
    }

    /* What happens next is about the output the focused window has been moved to */
    struct newm_view* focused = newm_view_find_focus(layout);
    const struct newm_view_state* s = focused ? newm_state_view(to, focused->id) : NULL;
    if(s && focused == focused_before && s->ws != ws_before) newm_view_note_workspace(focused, s);

    newm_camera_moves(layout, from, to);
    double factor = 1.;
    for(size_t i=0; i<layout->n_workspaces; i++) if(layout->workspaces[i].camera.active) factor = max(factor, layout->workspaces[i].camera.duration_factor);
    double duration = change->duration *= factor;
    /* Something apart from the state has changed, only what is displayed knows about how it was before */
    layout->start_from_display = change->always;

    struct newm_down lock_from = newm_down_default, lock_to = newm_down_default;
    lock_from.opacity = from->lock_perc;
    lock_to.opacity = to->lock_perc;
    newm_anim_start(layout, &layout->lock_anim, &(struct newm_interpolation){ .from = lock_from, .to = lock_to }, duration);
    struct newm_view* view;
    wl_list_for_each(view, &layout->views, link) newm_view_animate(view, from, to, duration);
    newm_widgets_animate(layout, from, to, duration);
    newm_focus_animate(layout, from, to, duration);
    newm_blocks_animate(layout, from, to, duration);
    newm_jump_animate(layout, from, to, duration);

    layout->start_from_display = false;
    newm_camera_moves(layout, NULL, NULL);
}

static bool is_finished(const struct newm_layout* layout){
    const struct newm_change* change = layout->change;
    if(!change->final) return true;
    double now = newm_now();
    if(layout->lock_anim.frame == 0) return now > change->started + change->duration + FRAME_TIMEOUT;
    return now > layout->lock_anim.started + change->duration;
}

static struct newm_change* next_change(struct newm_layout* layout){
    struct newm_change* change;
    wl_list_for_each(change, &layout->changes, link) if(change->overlay_safe) return change;
    return wl_list_empty(&layout->changes) ? NULL : wl_container_of(layout->changes.next, change, link);
}

void newm_layout_tick(struct newm_layout* layout){
    for(bool progress = true; progress;){
        progress = false;
        struct newm_change* change = next_change(layout);
        if(change && change->overlay){
            /* Everything typed from now on is a label, do not wait for an animation */
            if(!layout->overlay && (!layout->change || newm_overlay_waits(change->overlay))){
                wl_list_remove(&change->link);
                if(layout->change) finish_change(layout, true);
                newm_overlay_start(layout, change->overlay);
                free_change(change);
                progress = true;
            }
        }else if(change && (!layout->overlay || change->overlay_safe)){
            bool interrupts = layout->change;
            wl_list_remove(&change->link);
            if(interrupts) finish_change(layout, true);
            start_change(layout, change, interrupts);
            progress = true;
        }
        if(layout->change && is_finished(layout)){
            finish_change(layout, false);
            progress = true;
        }
    }

    bool constant_damage = newm_backgrounds_tick(layout) || layout->change || (layout->overlay && !newm_overlay_waits(layout->overlay));
    if(constant_damage != layout->constant_damage){
        layout->constant_damage = constant_damage;
        wm_server_set_constant_damage_mode(get_wm()->server, constant_damage);
    }
    if(layout->change) newm_layout_schedule_tick(layout, NEWM_TICK);
}

/* While there is something to display every frame calls newm_layout_tick, this is for everything else */
static int handle_tick(void* data){
    struct newm_layout* layout = data;
    layout->tick_at = 0.;
    if(layout->views_waiting){
        layout->views_waiting = false;
        newm_layout_request_frame();
    }
    if(conf.synchronous_update) newm_unref(newm_call(conf.synchronous_update, 0, NULL));
    double next = newm_focus_tick(layout);
    newm_layout_tick(layout);
    if(newm_type(conf.synchronous_update) == NEWM_FUNCTION) next = NEWM_TICK;
    if(next > 0.) newm_layout_schedule_tick(layout, next);
    return 0;
}

void newm_layout_schedule_tick(struct newm_layout* layout, double seconds){
    double at = newm_now() + seconds;
    if(layout->tick_at > 0. && layout->tick_at <= at) return;
    layout->tick_at = at;
    wl_event_source_timer_update(layout->tick_timer, max(1., ceil(seconds * 1000.)));
}

/*
 * Once per frame
 */
static void emit_workspaces(struct newm_layout* layout){
    layout->workspaces_changed = false;
    if(!wm_ipc_has_listeners(get_wm()->server, "workspace")){
        free(layout->last_workspaces);
        layout->last_workspaces = NULL;
        return;
    }
    struct json_object* json = newm_layout_describe_workspaces(layout);
    const char* workspaces = json_object_to_json_string(json);
    if(!layout->last_workspaces || strcmp(workspaces, layout->last_workspaces)){
        if(layout->last_workspaces) wm_ipc_emit(get_wm()->server, "workspace", "change", workspaces);
        free(layout->last_workspaces);
        layout->last_workspaces = strdup(workspaces);
    }
    json_object_put(json);
}

static void finish_sleep(struct newm_layout* layout){
    layout->sleeping = false;
    if(layout->bus) newm_bus_locked(layout->bus);
}

/* Back to the window used before, unless something else waits for the focus */
static void handle_unlocked(struct newm_layout* layout){
    const struct newm_view* focused = newm_view_find_focus(layout);
    struct newm_view* last = newm_view_find(layout, layout->last_window);
    const struct newm_view_state* s = last ? newm_state_view(layout->state, last->id) : NULL;
    if(s && !s->hidden && (!focused || focused->panel == NEWM_PANEL_LOCK)) newm_view_focus(last);
}

void newm_layout_update(struct newm_layout* layout){
    layout->now = newm_now();
    newm_layout_tick(layout);
    newm_overlay_frame(layout);

    if(layout->lock_anim.active) layout->lock_perc = newm_anim_frame(layout, &layout->lock_anim).opacity;
    else if(layout->lock_damaged) layout->lock_perc = layout->state->lock_perc;
    layout->lock_damaged = false;
    if(layout->lock_perc < .0001) layout->lock_perc = 0.;
    wm_set_locked(layout->lock_perc);
    if(layout->sleeping && layout->lock_perc >= 1.) finish_sleep(layout);
    bool locked = newm_layout_is_locked(layout);
    if(locked != layout->was_locked) newm_script_tell(layout, locked ? "lock" : "unlock", NULL);
    if(layout->was_locked && !locked) handle_unlocked(layout);
    layout->was_locked = locked;
    const struct newm_ws_state* active = newm_state_workspace(layout->state, newm_layout_active_workspace(layout)->handle);
    bool fullscreen = active && active->fullscreen;
    if(fullscreen != layout->was_fullscreen) newm_script_tell(layout, "fullscreen", newm_bool(fullscreen));
    layout->was_fullscreen = fullscreen;

    struct newm_view* view, *tmp;
    wl_list_for_each_safe(view, tmp, &layout->views, link) newm_view_update(view);
    struct newm_widget* widget;
    wl_list_for_each(widget, &layout->widgets, link) newm_widget_update(widget);
    if(layout->workspaces_changed) emit_workspaces(layout);
    /* It has stopped while there was nothing to see of it */
    if(newm_focus_loops(layout)) newm_layout_schedule_tick(layout, NEWM_TICK);
    if(layout->ipc) newm_ipc_changed(layout->ipc);
}

/*
 * Lock, fullscreen, and other changes of the state
 */
static void call_idle_callback(const char* event){
    newm_script_tell(newm, "idle", newm_string(event));
    if(!conf.idle_callback) return;
    struct newm_value* argument = newm_string(event);
    newm_unref(newm_call(conf.idle_callback, 1, &argument));
    newm_unref(argument);
}

static struct newm_view* find_lock_panel(struct newm_layout* layout){
    /* It may also provide layer surfaces to cover other outputs */
    struct newm_view* view;
    wl_list_for_each(view, &layout->views, link) if(view->panel == NEWM_PANEL_LOCK && !newm_view_is_layer(view)) return view;
    return NULL;
}

static void focus_lock_panel(struct newm_layout* layout){
    struct newm_view* view = find_lock_panel(layout);
    if(view) newm_view_focus(view);
    else wlr_log(WLR_INFO, "Waiting for the lock panel");
}

static void reduce_lock(struct newm_layout* layout, struct newm_change* change, struct newm_state** initial, struct newm_state** final){
    *final = newm_state_copy(layout->state);
    (*final)->lock_perc = 1.;
    (*final)->background_opacity = LOCKED_OPACITY;
    if(!change->flag) *initial = newm_state_copy(*final);
}

void newm_layout_run(struct newm_value* action){
    if(newm_type(action) == NEWM_STRING){
        newm_spawn(action->string);
        return;
    }
    struct newm_value* argument = newm_layout_value();
    newm_unref(newm_call(action, 1, &argument));
    newm_unref(argument);
}

bool newm_layout_lock(struct newm_layout* layout, bool anim, bool dim){
    if(layout->overlay && newm_overlay_waits(layout->overlay)) newm_overlay_exit(layout);
    if(wm_is_session_locked()){
        if(!wm_has_lock_client() && conf.lock_action) newm_layout_run(conf.lock_action);
        return true;
    }
    if(!newm_panels_available(NEWM_PANEL_LOCK)){
        if(!conf.lock_action){
            wlr_log(WLR_ERROR, "Not locking, there is no program to unlock again");
            return false;
        }
        newm_layout_run(conf.lock_action);
        if(dim) call_idle_callback("lock");
        return true;
    }
    if(layout->auth) newm_auth_lock(layout->auth);
    struct newm_change* change = newm_animate(layout, conf.anim_time, reduce_lock);
    change->flag = anim;
    change->then = focus_lock_panel;
    if(dim) call_idle_callback("lock");
    return true;
}

void newm_layout_session_lock(struct newm_layout* layout, bool locked){
    if(locked && layout->sleeping) finish_sleep(layout);
    /* Crashed, and nobody could unlock without it */
    if(locked && !wm_has_lock_client() && newm_now() - layout->lock_restarted > LOCK_RESTART_INTERVAL){
        layout->lock_restarted = newm_now();
        newm_layout_lock(layout, false, false);
    }
    newm_layout_damage(layout);
}

static void reduce_unlock(struct newm_layout* layout, struct newm_change* change, struct newm_state** initial, struct newm_state** final){
    *final = newm_state_copy(layout->state);
    (*final)->lock_perc = 0.;
    (*final)->background_opacity = 1.;
}

void newm_layout_unlock(struct newm_layout* layout){
    /* The animation might not even have started */
    bool locking = layout->change && layout->change->reduce == reduce_lock;
    struct newm_change* change;
    wl_list_for_each(change, &layout->changes, link) locking |= change->reduce == reduce_lock;
    if(layout->lock_perc == 0. && !locking) return;
    if(layout->auth) newm_auth_done(layout->auth);
    newm_animate(layout, conf.anim_time, reduce_unlock);
}

static void reduce_terminate(struct newm_layout* layout, struct newm_change* change, struct newm_state** initial, struct newm_state** final){
    *initial = newm_state_copy(layout->state);
    (*initial)->final = true;
    *final = newm_state_copy(*initial);
    (*final)->background_opacity = 0.;
}

static void handle_terminated(struct newm_layout* layout){
    wm_terminate();
}

void newm_layout_terminate(struct newm_layout* layout){
    struct newm_change* change = newm_animate(layout, conf.blend_time, reduce_terminate);
    change->then = handle_terminated;
    change->overlay_safe = true;
}

static void reduce_fullscreen(struct newm_layout* layout, struct newm_change* change, struct newm_state** initial, struct newm_state** final){
    struct newm_state* state = newm_state_copy(layout->state);
    int ws = newm_layout_active_workspace(layout)->handle;
    const struct newm_view* view = newm_view_find_focus(layout);
    if(view && !newm_view_is_tiled(view, state) && !newm_view_is_pinned(view, state)) view = NULL;
    if(view) ws = newm_state_view(state, view->id)->ws;
    if(change->i == 0 && newm_state_workspace(state, ws)->before_overview.fullscreen){
        newm_state_leave_fullscreen(state, ws, false);
        *final = state;
        return;
    }
    newm_state_set_overview(state, ws, false, 0);

    bool fullscreen = newm_state_workspace(state, ws)->fullscreen;
    if(fullscreen == (change->i > 0) && change->i >= 0){
        newm_state_free(state);
        return;
    }
    if(fullscreen){
        newm_state_leave_fullscreen(state, ws, false);
    }else if(view){
        newm_state_enter_fullscreen(state, view->id);
    }else{
        newm_state_free(state);
        return;
    }
    *final = state;
}

void newm_layout_toggle_fullscreen(struct newm_layout* layout, int fullscreen){
    newm_animate(layout, conf.anim_time, reduce_fullscreen)->i = fullscreen;
}

void newm_layout_show(struct newm_view* view, struct newm_state* state, bool whole){
    newm_view_focus(view);
    const struct newm_view_state* s = newm_state_view(state, view->id);
    if(s && s->hidden) newm_scratchpad_show(view, state);
    if(whole) newm_state_focus(state, view->id);
    else newm_state_look_at(state, view->id);
}

static void reduce_focus(struct newm_layout* layout, struct newm_change* change, struct newm_state** initial, struct newm_state** final){
    struct newm_view* view = newm_view_find(layout, change->view);
    if(!view) return;
    *final = newm_state_copy(layout->state);
    newm_layout_show(view, *final, !change->flag);
}

void newm_layout_focus_view(struct newm_layout* layout, struct newm_view* view){
    newm_animate(layout, conf.anim_time, reduce_focus)->view = view->id;
}

void newm_layout_go_to(struct newm_layout* layout, struct newm_view* view){
    struct newm_change* change = newm_animate(layout, conf.anim_time, reduce_focus);
    change->view = view->id;
    change->flag = true;
}

void newm_layout_launch(struct newm_layout* layout, const char* command){
    newm_overlay_exit(layout);
    newm_spawn(command);
}

/*
 * Input
 */
bool newm_layout_key(struct newm_layout* layout, bool pressed, const char* keysym){
    /* These are processed as modifiers */
    static const char* const ignored[] = { "Super_L", "Super_R", "Alt_L", "Alt_R", "Logo_L", "Logo_R", "Shift_L", "Shift_R",
        "Control_L", "Control_R", "ISO_Level3_Shift" };
    for(size_t i=0; i<sizeof(ignored) / sizeof(ignored[0]); i++) if(!strcmp(keysym, ignored[i])) return false;
    bool locked = newm_layout_is_locked(layout);
    if(!locked && newm_overlay_ready(layout) && newm_overlay_key(layout, pressed, keysym)) return true;
    return newm_keys_key(&layout->keys, pressed, keysym, layout->modifiers, locked);
}

void newm_layout_modifiers(struct newm_layout* layout, uint32_t depressed){
    uint32_t last = layout->modifiers;
    layout->modifiers = newm_modifiers(depressed);
    /* If a gesture has started before the modifier has been pressed it possibly has a meaning now */
    if(layout->modifiers & ~last) newm_gestures_reset(layout);
    if(newm_layout_is_locked(layout)) return;
    if(newm_overlay_ready(layout) && newm_overlay_modifiers(layout, layout->modifiers, last)) return;
    newm_keys_modifiers(&layout->keys, layout->modifiers, last, false);
}

bool newm_layout_motion(struct newm_layout* layout, double dx, double dy, double x, double y){
    layout->cursor_x = x;
    layout->cursor_y = y;
    newm_layout_update_active_workspace(layout);
    newm_focus_motion(layout);
    if(newm_layout_is_locked(layout)) return false;
    if(newm_gestures_motion(layout, dx, dy)) return true;
    if(newm_overlay_ready(layout)) newm_overlay_motion(layout, dx, dy);
    return false;
}

bool newm_layout_button(struct newm_layout* layout){
    return !newm_layout_is_locked(layout) && newm_overlay_ready(layout) && newm_overlay_button(layout);
}

bool newm_layout_axis(struct newm_layout* layout, bool horizontal, double delta){
    return !newm_layout_is_locked(layout) && newm_gestures_axis(layout, horizontal, delta);
}

/*
 * Idle
 */
enum { ACTIVE, IDLE, IDLE_LOCK, IDLE_PRESUSPEND, IDLE_SUSPEND };

/* When a level is reached, seconds without activity */
static double idle_time(int level){
    static const double default_times[] = { 120., 300., 600. };
    static const size_t indices[] = { [IDLE] = 0, [IDLE_LOCK] = 1, [IDLE_PRESUSPEND] = 2, [IDLE_SUSPEND] = 2 };
    size_t index = indices[level];
    double time = conf.idle_times ? newm_to_number(newm_at(conf.idle_times, index), INFINITY) : default_times[index];
    return level == IDLE_PRESUSPEND ? time - PRESUSPEND : time;
}

/* Activity only delays it: Checked again when the timer expires, instead of setting it with every movement of the mouse */
static void schedule_idle(struct newm_layout* layout){
    double next = INFINITY;
    for(int level = layout->idle_level + 1; level <= IDLE_SUSPEND; level++) next = min(next, idle_time(level));
    double left = max(0., layout->last_activity + next - newm_now());
    wl_event_source_timer_update(layout->idle_timer, isinf(next) ? 0 : (int)min(left * 1000., MAX_IDLE_DELAY) + 1);
}

void newm_layout_restart_idle(struct newm_layout* layout){
    layout->last_activity = newm_now();
    schedule_idle(layout);
}

void newm_layout_inhibit_idle(struct newm_layout* layout, bool inhibit){
    if(inhibit == layout->idle_inhibited) return;
    layout->idle_inhibited = inhibit;
    wm_inhibit_idle(inhibit);
    newm_layout_restart_idle(layout);
}

void newm_layout_activity(struct newm_layout* layout){
    layout->last_activity = newm_now();
    if(layout->idle_level == ACTIVE) return;
    layout->idle_level = ACTIVE;
    schedule_idle(layout);
    call_idle_callback("active");
}

static int handle_idle(void* data){
    struct newm_layout* layout = data;
    bool inhibited = layout->idle_inhibited;
    struct newm_view* view;
    wl_list_for_each(view, &layout->views, link) inhibited |= wm_view_is_inhibiting_idle(view->wm_view);
    if(inhibited) return 0; // Its end is where it starts to count, see newm_layout_restart_idle

    double elapsed = newm_now() - layout->last_activity;
    int level = IDLE_SUSPEND;
    while(level > ACTIVE && !(elapsed >= idle_time(level))) level--;
    bool reached = level > layout->idle_level;
    if(reached) layout->idle_level = level;
    schedule_idle(layout);
    if(!reached) return 0;

    static const char* const events[] = { "active", "idle", "idle-lock", "idle-presuspend", "idle-suspend" };
    call_idle_callback(events[level]);
    if(level == IDLE_LOCK) newm_layout_lock(layout, true, false);
    if(level == IDLE_SUSPEND && conf.suspend_command) newm_spawn(conf.suspend_command);
    return 0;
}

void newm_layout_sleep(struct newm_layout* layout, bool sleep){
    call_idle_callback(sleep ? "sleep" : "wakeup");
    if(!sleep) newm_layout_activity(layout);
    bool locking = conf.lock_on_wakeup && newm_layout_lock(layout, !sleep, false);
    layout->sleeping = sleep;
    if(sleep && (!locking || wm_is_session_locked())) finish_sleep(layout);
    else if(sleep) newm_layout_request_frame();
}

/*
 * Configuration
 */
static bool is_file(const char* path){
    struct stat info;
    return !stat(path, &info) && S_ISREG(info.st_mode);
}

static char* find_config(const struct newm_layout* layout){
    char* path = NULL;
    if(layout->config_path){
        path = strdup(layout->config_path);
    }else{
        const char* home = getenv("HOME");
        if(asprintf(&path, "%s/.config/newm/config.%s", home ? home : "", layout->frontend->extension) < 0) abort();
    }
    if(is_file(path)) return path;
    free(path);
    if(asprintf(&path, "/etc/newm/config.%s", layout->frontend->extension) < 0) abort();
    if(is_file(path)) return path;
    free(path);
    return strdup(layout->frontend->default_config);
}

bool newm_layout_load_config(struct newm_layout* layout, bool fallback, char** error){
    char* path = find_config(layout);
    wlr_log(WLR_INFO, "Loading config at %s", path);
    newm_script_load();
    struct newm_value* source = layout->frontend->load(path, error);
    newm_script_loaded(layout, source);
    free(path);
    if(!source){
        wlr_log(WLR_ERROR, "Error loading config: %s", *error ? *error : "unknown");
        if(!fallback) return false;
        char* default_error = NULL;
        newm_script_load();
        source = layout->frontend->load(layout->frontend->default_config, &default_error);
        newm_script_loaded(layout, source);
        if(!source) wlr_log(WLR_ERROR, "Error loading default config: %s", default_error ? default_error : "unknown");
        free(default_error);
    }
    newm_config_apply(source);
    newm_easing_reset();
    return true;
}

/* Bars and blocks follow the configuration */
static void reduce_same(struct newm_layout* layout, struct newm_change* change, struct newm_state** initial, struct newm_state** final){
    *final = newm_state_copy(layout->state);
}

static void setup_core(struct newm_layout* layout){
    wm_config_reset_default(&layout->core_config);
    newm_config_apply_core(&layout->core_config, layout->debug);
    wm_config_reconfigure(&layout->core_config, get_wm()->server);
}

void newm_layout_setup(struct newm_layout* layout, bool reconfigure){
    for(size_t i=0; i<layout->n_workspaces; i++) layout->workspaces[i].prevent_anim = false;
    for(size_t i=0; i<layout->n_outputs; i++){
        struct newm_workspace* ws = newm_layout_workspace_at(layout, layout->outputs[i].x, layout->outputs[i].y);
        if(ws) ws->prevent_anim |= prevents_anim(&layout->outputs[i]);
    }
    newm_widgets_setup(layout);

    struct newm_value* bindings = newm_ref(conf.key_bindings);
    if(newm_type(bindings) == NEWM_FUNCTION){
        struct newm_value* argument = newm_layout_value();
        newm_unref(bindings);
        bindings = newm_call(conf.key_bindings, 1, &argument);
        newm_unref(argument);
    }
    newm_keys_set(&layout->keys, bindings);
    newm_unref(bindings);

    newm_gestures_setup(layout);
    schedule_idle(layout);
    if(reconfigure){
        struct newm_view* view;
        wl_list_for_each(view, &layout->views, link) if(view->mapped) newm_view_reconfigure(view);
        newm_animate(layout, conf.anim_time, reduce_same);
    }
    newm_layout_damage(layout);
    newm_layout_request_frame();
    newm_layout_schedule_tick(layout, 0.);
}

bool newm_layout_update_config(struct newm_layout* layout, char** error){
    if(!newm_layout_load_config(layout, false, error)) return false;
    setup_core(layout);
    newm_layout_setup(layout, true);
    newm_panels_reconfigure();
    if(conf.on_reconfigure) newm_unref(newm_call(conf.on_reconfigure, 0, NULL));
    return true;
}

static struct newm_value* merge(const struct newm_value* base, struct newm_value* over){
    if(newm_type(base) != NEWM_TABLE || newm_type(over) != NEWM_TABLE) return newm_ref(over);
    struct newm_value* table = newm_table();
    for(size_t i=0; i<base->list.n; i++) newm_table_set(table, base->list.keys[i], newm_ref(base->list.items[i]));
    for(size_t i=0; i<over->list.n; i++) newm_table_set(table, over->list.keys[i], merge(newm_get(base, over->list.keys[i]), over->list.items[i]));
    return table;
}

void newm_layout_set_options(struct newm_layout* layout, struct newm_value* options){
    newm_config_apply(merge(conf.source, options));
    newm_easing_reset();
    if(options->list.n == 1 && newm_get(options, "background")){
        newm_backgrounds_setup(layout);
        return;
    }
    if(newm_get(options, "wm") || newm_get(options, "outputs")) setup_core(layout);
    newm_layout_setup(layout, true);
}

/*
 * Lifetime
 */
void newm_layout_init(struct newm_layout* layout){
    layout->loop = get_wm()->server->wl_event_loop;
    wl_list_init(&layout->views);
    wl_list_init(&layout->focus_order);
    wl_list_init(&layout->widgets);
    wl_list_init(&layout->borders);
    wl_list_init(&layout->block_widgets);
    wl_list_init(&layout->static_widgets);
    wl_list_init(&layout->wallpapers);
    wl_list_init(&layout->backgrounds);
    wl_list_init(&layout->labels);
    wl_list_init(&layout->blocks);
    wl_list_init(&layout->scratchpad);
    wl_list_init(&layout->changes);
    layout->focused_workspace = -1;
    layout->focus.turn_started = -1.;
    layout->focus.hidden = true;
    layout->focus.box = newm_down_default;
    layout->last_activity = layout->now = newm_now();
    layout->tick_timer = wl_event_loop_add_timer(layout->loop, handle_tick, layout);
    layout->idle_timer = wl_event_loop_add_timer(layout->loop, handle_idle, layout);

    layout->workspaces = calloc(1, sizeof(struct newm_workspace));
    if(!layout->workspaces) abort();
    layout->workspaces[0] = (struct newm_workspace){ .width = 1280, .height = 720 };
    layout->n_workspaces = 1;
    layout->state = newm_state_new();
    sync_workspaces(layout, layout->state);
}

static void reduce_fade_in(struct newm_layout* layout, struct newm_change* change, struct newm_state** initial, struct newm_state** final){
    *final = newm_state_copy(layout->state);
    (*final)->background_opacity = 1.;
}

static int handle_start_timer(void* data){
    struct newm_layout* layout = data;
    if(!layout->faded_in){
        layout->faded_in = true;
        newm_animate(layout, conf.blend_time, reduce_fade_in);
    }
    if(!layout->auth || !newm_auth_is_greeter(layout->auth)) return 0;
    if(!find_lock_panel(layout)){
        wl_event_source_timer_update(layout->start_timer, FADE_IN_DELAY);
        return 0;
    }
    newm_layout_lock(layout, true, false);
    newm_auth_init_session(layout->auth);
    return 0;
}

void newm_layout_ready(struct newm_layout* layout){
    layout->ready = true;
    newm_layout_setup(layout, false);
    layout->auth = newm_auth_create(layout);
    /* Before starting anything which might want to connect */
    layout->ipc = newm_ipc_create(layout);
    layout->bus = newm_bus_create(layout);
    newm_panels_start(layout);

    wm_update_cursor(true, WM_CURSOR_MIN, WM_CURSOR_MIN);
    newm_script_start(layout);
    if(conf.on_startup) newm_unref(newm_call(conf.on_startup, 0, NULL));
    layout->start_timer = wl_event_loop_add_timer(layout->loop, handle_start_timer, layout);
    wl_event_source_timer_update(layout->start_timer, FADE_IN_DELAY);
}

void newm_layout_finish(struct newm_layout* layout){
    newm_panels_stop();
    newm_gestures_finish(layout);
    if(layout->bus) newm_bus_destroy(layout->bus);
    if(layout->ipc) newm_ipc_destroy(layout->ipc);
    if(layout->auth) newm_auth_destroy(layout->auth);
    newm_helpers_finish();

    struct newm_change* change, *tmp_change;
    wl_list_for_each_safe(change, tmp_change, &layout->changes, link){
        if(change->overlay) newm_overlay_free(change->overlay);
        wl_list_remove(&change->link);
        free_change(change);
    }
    if(layout->change) free_change(layout->change);
    if(layout->overlay) newm_overlay_free(layout->overlay);
    layout->change = NULL;
    layout->overlay = NULL;

    /* Nothing to animate when windows are not part of the state */
    newm_state_free(layout->state);
    layout->state = newm_state_new();
    struct newm_view* view, *tmp_view;
    wl_list_for_each_safe(view, tmp_view, &layout->views, link) newm_view_destroy(view);
    newm_widgets_destroy(&layout->static_widgets);
    newm_backgrounds_destroy(layout);
    newm_widgets_destroy(&layout->borders);
    newm_widgets_destroy(&layout->block_widgets);
    newm_widgets_destroy(&layout->labels);

    struct wl_event_source* sources[] = { layout->tick_timer, layout->idle_timer, layout->bar_timer, layout->start_timer };
    for(size_t i=0; i<sizeof(sources) / sizeof(sources[0]); i++) if(sources[i]) wl_event_source_remove(sources[i]);
    newm_script_finish();
    newm_keys_finish(&layout->keys);
    newm_state_free(layout->state);
    free_outputs(layout);
    free(layout->workspaces);
    free(layout->views_by_id);
    if(layout->marks) lh_table_free(layout->marks);
    free(layout->last_workspaces);
}

/*
 * Description, used by bars and newmctl
 */
struct json_object* newm_layout_describe(struct newm_layout* layout){
    const struct newm_state* state = layout->state;
    struct json_object* json = json_object_new_object(), *windows = json_object_new_array(), *workspaces = json_object_new_array();
    struct json_object* focused = NULL;

    struct newm_view* view;
    wl_list_for_each(view, &layout->views, link){
        const struct newm_view_state* s = newm_state_view(state, view->id);
        if(!s || s->is_layer || view->panel != NEWM_PANEL_NONE) continue;
        if(view->up.focused && !focused) focused = json_object_new_uint64(view->id);
        struct json_object* window = json_object_new_object();
        json_object_object_add(window, "id", json_object_new_uint64(view->id));
        json_object_object_add(window, "title", json_object_new_string(newm_view_title(view)));
        json_object_object_add(window, "app_id", json_object_new_string(newm_view_app_id(view)));
        json_object_object_add(window, "workspace", json_object_new_int(s->ws));
        json_object_object_add(window, "tiled", json_object_new_boolean(s->is_tiled));
        json_object_object_add(window, "i", json_object_new_double(s->i));
        json_object_object_add(window, "j", json_object_new_double(s->j));
        json_object_object_add(window, "w", json_object_new_double(s->w));
        json_object_object_add(window, "h", json_object_new_double(s->h));
        json_object_array_add(windows, window);
    }

    for(size_t i=0; i<layout->n_workspaces; i++){
        const struct newm_workspace* ws = &layout->workspaces[i];
        const struct newm_ws_state* s = newm_state_workspace(state, ws->handle);
        struct json_object* workspace = json_object_new_object(), *outputs = json_object_new_array();
        for(size_t o=0; o<layout->n_outputs; o++){
            if(newm_layout_workspace_at(layout, layout->outputs[o].x, layout->outputs[o].y) == ws) json_object_array_add(outputs, json_object_new_string(layout->outputs[o].name));
        }
        json_object_object_add(workspace, "id", json_object_new_int(ws->handle));
        json_object_object_add(workspace, "outputs", outputs);
        json_object_object_add(workspace, "i", json_object_new_double(s->i));
        json_object_object_add(workspace, "j", json_object_new_double(s->j));
        json_object_object_add(workspace, "size", json_object_new_double(s->size));
        json_object_object_add(workspace, "overview", json_object_new_boolean(s->overview));
        json_object_object_add(workspace, "fullscreen", json_object_new_boolean(s->fullscreen));
        json_object_array_add(workspaces, workspace);
    }

    json_object_object_add(json, "locked", json_object_new_boolean(newm_layout_is_locked(layout)));
    json_object_object_add(json, "active_workspace", json_object_new_int(newm_layout_active_workspace(layout)->handle));
    json_object_object_add(json, "focused", focused);
    json_object_object_add(json, "windows", windows);
    json_object_object_add(json, "workspaces", workspaces);
    return json;
}

struct json_object* newm_layout_describe_workspaces(struct newm_layout* layout){
    struct json_object* json = newm_layout_describe(layout);
    struct json_object* workspaces = json_object_get(json_object_object_get(json, "workspaces")), *windows = json_object_object_get(json, "windows");
    int active = json_object_get_int(json_object_object_get(json, "active_workspace"));
    for(size_t i=0; i<json_object_array_length(workspaces); i++){
        struct json_object* workspace = json_object_array_get_idx(workspaces, i), *ids = json_object_new_array();
        int id = json_object_get_int(json_object_object_get(workspace, "id"));
        char name[16];
        snprintf(name, sizeof(name), "%d", id);
        for(size_t w=0; w<json_object_array_length(windows); w++){
            struct json_object* window = json_object_array_get_idx(windows, w);
            if(json_object_get_int(json_object_object_get(window, "workspace")) == id) json_object_array_add(ids, json_object_get(json_object_object_get(window, "id")));
        }
        json_object_object_add(workspace, "name", json_object_new_string(name));
        json_object_object_add(workspace, "active", json_object_new_boolean(id == active));
        json_object_object_add(workspace, "windows", ids);
    }
    json_object_put(json);
    return workspaces;
}

/*
 * Commands
 */
static void reduce_clean(struct newm_layout* layout, struct newm_change* change, struct newm_state** initial, struct newm_state** final){
    *final = newm_state_copy(layout->state);
    for(size_t i=(*final)->n_views; i>0; i--){
        uint64_t id = (*final)->views[i - 1].id;
        if(newm_view_find(layout, id)) continue;
        wlr_log(WLR_INFO, "Detected orphan state: %lu", (unsigned long)id);
        newm_state_remove_view(*final, id);
    }
}

static bool fail(char** message, const char* reason){
    *message = strdup(reason);
    return false;
}

static struct newm_value* parse_argument(const char* word){
    if(!strcmp(word, "true") || !strcmp(word, "false")) return newm_bool(!strcmp(word, "true"));
    if(*word == '[' || *word == '{'){
        struct json_object* json = json_tokener_parse(word);
        struct newm_value* value = json ? newm_from_json(json) : newm_string(word);
        json_object_put(json);
        return value;
    }
    char* end;
    double number = strtod(word, &end);
    return *word && !*end ? newm_number(number) : newm_string(word);
}

static void set_result(struct newm_value* result, char** message){
    if(newm_type(result) == NEWM_STRING){
        *message = strdup(result->string);
    }else if(result){
        struct json_object* json = newm_to_json(result);
        *message = strdup(json_object_to_json_string(json));
        json_object_put(json);
    }
    newm_unref(result);
}

static bool run_with(const char* name, struct newm_value* arguments, char** message){
    struct newm_value* result = newm_action(name, arguments->list.n, arguments->list.items, message);
    newm_unref(arguments);
    if(*message) return false;
    set_result(result, message);
    return true;
}

static bool run_action(const char* name, const char* argument, char** message){
    struct newm_value* arguments = newm_list();
    char* copy = strdup(argument ? argument : ""), *rest = copy, *word;
    while((word = strsep(&rest, " "))) if(*word) newm_list_add(arguments, parse_argument(word));
    free(copy);
    return run_with(name, arguments, message);
}

bool newm_layout_run_action(const char* name, size_t n_words, const char* const* words, char** message){
    struct newm_value* arguments = newm_list();
    for(size_t i=0; i<n_words; i++) newm_list_add(arguments, i == 0 && newm_action_takes_name(name) ? newm_string(words[i]) : parse_argument(words[i]));
    *message = NULL;
    return run_with(name, arguments, message);
}

static char* debug_string(struct newm_layout* layout){
    struct json_object* json = newm_layout_describe(layout);
    char* text = strdup(json_object_to_json_string_ext(json, JSON_C_TO_STRING_PRETTY | JSON_C_TO_STRING_SPACED | JSON_C_TO_STRING_NOSLASHESCAPE));
    json_object_put(json);
    return text;
}

bool newm_layout_command(struct newm_layout* layout, const char* command, const char* argument, char** message){
    *message = NULL;
    bool has_argument = argument && *argument;

    if(!strcmp(command, "lock")){
        if(!newm_layout_lock(layout, has_argument && strstr(argument, "anim"), has_argument && strstr(argument, "dim"))) return fail(message, "There is no lock screen");
    }else if(!strcmp(command, "start-panel")){
        /* <name> [<command>] */
        if(!has_argument) return fail(message, "Expected a panel");
        char* name = strdup(argument), *program = strchr(name, ' ');
        if(program) *program++ = 0;
        bool started = newm_panels_request(name, program);
        free(name);
        if(!started) return fail(message, "Expected lock, launcher, or bar, top_bar, bottom_bar and a command");
    }else if(!strcmp(command, "unlock")){
        if(!conf.enable_unlock_command) return fail(message, "Disabled");
        if(wm_is_session_locked()) return fail(message, "Only the program which has locked the session can do that");
        newm_layout_unlock(layout);
    }else if(!strcmp(command, "config")){
        *message = newm_config_describe();
    }else if(!strcmp(command, "update-config")){
        return newm_layout_update_config(layout, message);
    }else if(!strcmp(command, "eval")){
        if(!has_argument || !layout->frontend->eval) return fail(message, has_argument ? "Not possible with this configuration" : "Expected code");
        struct newm_value* result = layout->frontend->eval(argument, message);
        if(*message) return false;
        set_result(result, message);
    }else if(!strcmp(command, "debug")){
        *message = debug_string(layout);
    }else if(!strcmp(command, "inhibit-idle") || !strcmp(command, "finish-inhibit-idle")){
        newm_layout_inhibit_idle(layout, !strcmp(command, "inhibit-idle"));
    }else if(!strcmp(command, "launcher")){
        if(!has_argument) return fail(message, "Expected a command");
        newm_layout_launch(layout, argument);
    }else if(!strcmp(command, "spawn")){
        if(!has_argument) return fail(message, "Expected a command");
        pid_t pid = newm_script_spawn(layout, argument);
        if(pid < 0) return fail(message, "Could not start it");
        if(asprintf(message, "%d", (int)pid) < 0) abort();
    }else if(!strcmp(command, "allow-agents")){
        if(!has_argument) return fail(message, "Expected the password");
        if(!layout->auth || !newm_auth_allow_agents(layout->auth, argument)) return fail(message, "Not possible now");
    }else if(!strcmp(command, "refuse-agents")){
        if(layout->auth) newm_auth_refuse_agents(layout->auth);
    }else if(!strcmp(command, "launcher-entries")){
        struct newm_value* launcher = newm_table();
        newm_table_set(launcher, "entries", newm_ref(conf.launcher_entries));
        struct newm_value* shortcuts = newm_table();
        newm_table_set(launcher, "shortcuts", shortcuts);
        /* By the key to press */
        const struct newm_value* given = conf.launcher_shortcuts;
        bool named = newm_type(given) == NEWM_TABLE;
        for(size_t i=0; i<(named ? given->list.n : newm_length(given)); i++){
            char key[24];
            snprintf(key, sizeof(key), "%zu", i + 1);
            newm_table_set(shortcuts, named ? given->list.keys[i] : key, newm_ref(given->list.items[i]));
        }
        struct json_object* json = newm_to_json(launcher);
        *message = strdup(json_object_to_json_string(json));
        json_object_put(json);
        newm_unref(launcher);
    }else if(!strcmp(command, "close-launcher")){
        if(newm_overlay_is_launcher(layout->overlay)) newm_overlay_exit(layout);
    }else if(!strcmp(command, "open-virtual-output") || !strcmp(command, "close-virtual-output")){
        if(!has_argument) return fail(message, "Expected a name");
        if(!strcmp(command, "open-virtual-output")) wm_open_virtual_output(argument);
        else wm_close_virtual_output(argument);
    }else if(!strcmp(command, "clean")){
        newm_animate(layout, conf.anim_time, reduce_clean);
    }else if(!strcmp(command, "overview")){
        return run_action("toggle_overview", NULL, message);
    }else if(!strcmp(command, "fullscreen")){
        newm_layout_toggle_fullscreen(layout, -1);
    }else if(!strcmp(command, "name-block") || !strcmp(command, "color-block")){
        struct newm_value* value = has_argument ? newm_string(argument) : NULL;
        newm_unref(newm_action(!strcmp(command, "name-block") ? "name_block" : "color_block", 1, &value, message));
        newm_unref(value);
        return !*message;
    }else if(!strcmp(command, "terminate")){
        newm_layout_terminate(layout);
    }else if(!strcmp(command, "focus-view") || !strcmp(command, "close-view")){
        struct newm_view* view = has_argument ? newm_view_find(layout, strtoull(argument, NULL, 10)) : NULL;
        if(!view) return fail(message, "Unknown view");
        if(!strcmp(command, "focus-view")){
            newm_layout_focus_view(layout, view);
        }else{
            view->pending_close = true;
            newm_layout_request_frame();
        }
    }else if(!strcmp(command, "current-window-title")){
        const struct newm_view* view = newm_view_focused(layout);
        *message = strdup(view ? newm_view_title(view) : "no focused window");
    }else if(newm_has_action(command)){
        return run_action(command, argument, message);
    }else{
        if(asprintf(message, "Unknown command %s", command) < 0) *message = NULL;
        return false;
    }
    return true;
}
