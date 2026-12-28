#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "layout.h"
#include "minmax.h"

#define END_MSEC 300

struct newm_gesture* newm_gesture_start(struct newm_layout* layout, const char* kind){
    struct newm_gesture* gesture = calloc(1, sizeof(struct newm_gesture));
    if(!gesture) abort();
    snprintf(gesture->kind, sizeof(gesture->kind), "%s", kind);
    if(newm_overlay_gesture(layout, gesture)) return gesture;
    free(gesture);
    return NULL;
}

static bool start(struct newm_layout* layout, uint32_t fingers){
    if(layout->gestures.captured) return true;
    if(!conf.gestures_c) return false;
    char kind[16];
    snprintf(kind, sizeof(kind), fingers > 1 ? "swipe-%u" : "move-%u", fingers);
    layout->gestures.captured = newm_gesture_start(layout, kind);
    return layout->gestures.captured;
}

static bool update(struct newm_layout* layout, double dx, double dy){
    struct newm_gesture* gesture = layout->gestures.captured;
    if(!gesture) return false;
    dx /= conf.gestures_c_scale;
    dy /= conf.gestures_c_scale;
    gesture->delta_x += dx;
    gesture->delta_y += dy;
    gesture->delta2_s += dx * dx + dy * dy;
    gesture->has_values = true;
    return true;
}

static bool end(struct newm_layout* layout){
    struct newm_gesture* gesture = layout->gestures.captured;
    if(!gesture) return false;
    layout->gestures.captured = NULL;
    wl_event_source_timer_update(layout->gestures.timer, 0);
    newm_gesture_end(layout, gesture);
    return true;
}

static int handle_end(void* data){
    end(data);
    return 0;
}

void newm_gestures_setup(struct newm_layout* layout){
    struct newm_gestures* gestures = &layout->gestures;
    if(!gestures->timer) gestures->timer = wl_event_loop_add_timer(layout->loop, handle_end, layout);
    if(conf.gestures_evdev && !gestures->evdev) gestures->evdev = newm_evdev_create(layout);
    if(!conf.gestures_evdev && gestures->evdev){
        newm_evdev_destroy(gestures->evdev);
        gestures->evdev = NULL;
    }
}

void newm_gestures_finish(struct newm_layout* layout){
    struct newm_gestures* gestures = &layout->gestures;
    if(gestures->evdev) newm_evdev_destroy(gestures->evdev);
    if(gestures->timer) wl_event_source_remove(gestures->timer);
    free(gestures->captured);
    *gestures = (struct newm_gestures){ 0 };
}

static bool use_evdev(struct newm_layout* layout){
    return layout->gestures.evdev && newm_evdev_has_touchpads(layout->gestures.evdev);
}

bool newm_gestures_swipe_begin(struct newm_layout* layout, uint32_t fingers){
    return !use_evdev(layout) && start(layout, fingers);
}

bool newm_gestures_swipe_update(struct newm_layout* layout, double dx, double dy){
    return !use_evdev(layout) && update(layout, dx, dy);
}

bool newm_gestures_swipe_end(struct newm_layout* layout){
    return !use_evdev(layout) && end(layout);
}

static bool endless(struct newm_layout* layout, uint32_t fingers, double dx, double dy){
    if(use_evdev(layout)) return newm_evdev_is_captured(layout->gestures.evdev);
    if(!start(layout, fingers)) return false;
    wl_event_source_timer_update(layout->gestures.timer, END_MSEC);
    return update(layout, dx, dy);
}

bool newm_gestures_motion(struct newm_layout* layout, double dx, double dy){
    return endless(layout, 1, dx, dy);
}

bool newm_gestures_axis(struct newm_layout* layout, bool horizontal, double delta){
    /* Assumes natural scrolling */
    return endless(layout, 2, horizontal ? -delta : 0., horizontal ? 0. : -delta);
}

void newm_gestures_reset(struct newm_layout* layout){
    if(layout->gestures.evdev) newm_evdev_reset(layout->gestures.evdev);
}

/*
 * Grid
 */
void newm_grid_init(struct newm_grid* grid, int x0, int x1, double initial, double overshoot, double snap){
    *grid = (struct newm_grid){ .x0 = x0, .x1 = x1, .allow_out_of_bounds = true, .overshoot = overshoot, .snap = snap, .initial = initial };
}

static void bounds(struct newm_grid* grid, double x, int* x0, int* x1){
    if(grid->x0 <= x && x <= grid->x1) grid->allow_out_of_bounds = false;
    *x0 = grid->allow_out_of_bounds && x < grid->x0 ? (int)floor(x) : grid->x0;
    *x1 = grid->allow_out_of_bounds && x > grid->x1 ? (int)ceil(x) : grid->x1;
}

/* From 0 to 1, stays close to the ends */
static double snapped(double y, double snap){
    return y <= 0. ? 0. : 1. / (1. + pow((1. - y) / y, snap));
}

/* How far beyond the end, for a distance of y */
static double beyond(const struct newm_grid* grid, double y){
    if(grid->snap != 1.) return grid->overshoot * snapped(min(1., y), grid->snap);
    return grid->overshoot > 0. ? grid->overshoot * (1. - 1. / (1. + y / grid->overshoot)) : 0.;
}

double newm_grid_at(struct newm_grid* grid, double x, double now){
    int x0, x1;
    bounds(grid, x, &x0, &x1);
    double output;
    if(x < x0) output = x0 - beyond(grid, x0 - x);
    else if(x < x1) output = floor(x) + snapped(x - floor(x), grid->snap);
    else output = x1 + beyond(grid, x - x1);

    if(grid->started && now > grid->last_t){
        grid->speed = (x - grid->last_x) / (now - grid->last_t);
        grid->has_speed = true;
    }
    if(!grid->started || now > grid->last_t){
        grid->last_x = x;
        grid->last_t = now;
    }
    grid->started = true;
    grid->last_output = output;
    return output;
}

int newm_grid_final(struct newm_grid* grid, double max_throw, double* duration){
    if(max_throw < 0.) max_throw = 1. - conf.grid_min_dist;
    *duration = 0.;
    if(!grid->started) return grid->initial;

    int x0, x1;
    double x = grid->last_output, speed = grid->has_speed ? grid->speed : 0.;
    bounds(grid, x, &x0, &x1);

    /* The faster, the further */
    static const double default_throw[] = { 1., 5., 15. };
    size_t n_throw = conf.grid_throw_ps ? newm_length(conf.grid_throw_ps) : 3;
    int steps = 0;
    while((size_t)steps < n_throw && fabs(speed) >= (conf.grid_throw_ps ? newm_to_number(newm_at(conf.grid_throw_ps, steps), 0.) : default_throw[steps])) steps++;

    double direction = speed > 0. ? 1. : -1.;
    double final = rint(x);
    /* The closest one is ahead already */
    if(steps > 0 && (final - x) * direction > 0.) steps--;
    for(; steps > 0 && speed != 0. && fabs(final + direction - x) < max_throw; steps--) final += direction;
    final = min(x1, max(x0, final));

    double distance = fabs(x - final);
    *duration = min(distance * conf.grid_time_scale, distance / max(fabs(speed), .01));
    return final;
}

int newm_hysteresis_at(struct newm_hysteresis* hysteresis, double value){
    int lower = floor(value), upper = ceil(value);
    if(hysteresis->at != lower && hysteresis->at != upper) hysteresis->at = rint(value);

    double d_lower = value - lower, d_upper = upper - value;
    if(d_lower + hysteresis->amount < d_upper && hysteresis->at == upper) hysteresis->at = lower;
    if(d_upper + hysteresis->amount < d_lower && hysteresis->at == lower) hysteresis->at = upper;
    return hysteresis->at;
}
