#include <math.h>
#include <stdlib.h>
#include <string.h>

#include "wm/wm.h"
#include "wm/wm_layout.h"
#include "wm/wm_server.h"
#include "wm/wm_widget.h"

#include "layout.h"
#include "minmax.h"

/*
 * Border around the focused window. There is one widget for each output, on those where it is not visible it surrounds the output
 */
#define REACTIVE_MARGIN 14. // Space for its glow
#define LIGHT_INTERVAL .008 // The cursor possibly reports more often than there are frames
#define LOOP_STEP (1. / 255.) // A display does not show less, so none of the frames is missed
#define LOOP_MIN_INTERVAL (1. / 60.)
#define LOOP_MAX_INTERVAL NEWM_TICK
#define N_PARAMS 16
#define ANGLE 8 // Among the parameters

static bool has_gradient(void){
    return *newm_to_string(conf.focus_primary, "") || *newm_to_string(conf.focus_secondary, "") ||
        newm_type(conf.focus_primary) == NEWM_LIST || newm_type(conf.focus_secondary) == NEWM_LIST;
}

static double difference(double a, double alpha_a, double b, double alpha_b){
    return fabs(a * alpha_a - b * alpha_b);
}

/* The gradient changes most in the corners, half of a diagonal away from its center */
static double loop_interval(double period){
    struct newm_color a = newm_color(conf.focus_primary, ""), b = newm_color(conf.focus_secondary, "");
    double most = max(difference(a.r, a.a, b.r, b.a), max(difference(a.g, a.a, b.g, b.a), difference(a.b, a.a, b.b, b.a)));
    double speed = most * M_SQRT1_2 * 2. * M_PI / fabs(period);
    return min(LOOP_MAX_INTERVAL, max(LOOP_MIN_INTERVAL, LOOP_STEP / max(speed, 1e-6)));
}

static double turn_progress(const struct newm_layout* layout){
    return min(1., max(0., (newm_now() - layout->focus.turn_started) / conf.focus_turn_time));
}

static double get_angle(const struct newm_layout* layout){
    double angle = conf.focus_angle + layout->focus.turned + layout->focus.loop_angle;
    if(layout->focus.turn_started >= 0.) angle += conf.focus_turn * newm_ease_out(turn_progress(layout));
    return angle;
}

/* Once it is over */
static double get_turned(const struct newm_layout* layout){
    return fmod(layout->focus.turned + (layout->focus.turn_started >= 0. ? conf.focus_turn : 0.), 360.);
}

/* The last frame is at the final angle */
static bool is_turning(struct newm_layout* layout){
    if(layout->focus.turn_started < 0.) return false;
    if(newm_now() - layout->focus.turn_started > conf.focus_turn_time + .1){
        layout->focus.turned = get_turned(layout);
        layout->focus.turn_started = -1.;
        return false;
    }
    return true;
}

static void update_primitive(struct newm_widget* widget){
    double scale = newm_layout_output(widget->layout, widget->output)->scale;
    struct newm_color a, b;
    float angle = 0.;
    if(has_gradient()){
        a = newm_color(conf.focus_primary, "");
        b = newm_color(conf.focus_secondary, "");
        angle = get_angle(widget->layout);
        widget->widget->angle_at_rest = conf.focus_angle + get_turned(widget->layout);
    }else{
        a = b = newm_color(conf.focus_color, "#19CEEB55");
    }
    float params[N_PARAMS] = { a.r, a.g, a.b, a.a, b.r, b.g, b.b, b.a, angle, widget->border.radius * scale, ceil(conf.focus_width * scale) }; // Whole pixels, it would not reach the window otherwise
    if(!conf.focus_reactive){
        newm_widget_primitive(widget, "rounded_corners_border", 0, NULL, 11, params);
        return;
    }
    params[11] = REACTIVE_MARGIN * scale;
    params[12] = (widget->border.lit ? widget->border.light_x : -1e5) * scale;
    params[13] = (widget->border.lit ? widget->border.light_y : -1e5) * scale;
    params[14] = max(1., conf.focus_reactive_distance) * scale;
    params[15] = max(0., conf.focus_reactive_strength);
    newm_widget_primitive(widget, "reactive_border", 0, NULL, 16, params);
}

/*
 * A step of the loop changes nothing but the angle, like a client drawing: Neither is the layout updated for it, nor does the
 * server ask afterwards whether anything else moves. Returns false if there is more to be done
 */
static bool turn(struct newm_widget* widget){
    const struct wm_widget* drawn = widget->widget;
    if(widget->damaged || widget->anim.active || !drawn->primitive.name) return false;
    float params[N_PARAMS];
    memcpy(params, drawn->primitive.params_float, drawn->primitive.n_params_float * sizeof(float));
    params[ANGLE] = get_angle(widget->layout);
    newm_widget_primitive(widget, drawn->primitive.name, 0, NULL, drawn->primitive.n_params_float, params);
    return true;
}

static bool is_near(const struct newm_widget* widget){
    if(!widget->border.has_box) return false;
    const struct newm_box* box = &widget->border.box;
    double x = widget->layout->cursor_x, y = widget->layout->cursor_y;
    double dx = max(box->x - x, x - box->x - box->w), dy = max(box->y - y, y - box->y - box->h);
    double distance = max(dx, dy) > 0. ? hypot(max(dx, 0.), max(dy, 0.)) : -max(dx, dy);
    return distance < conf.focus_reactive_distance;
}

static void finish_frame(struct newm_widget* widget, struct newm_down* down){
    if(is_turning(widget->layout)) widget->damaged = true;
    if(conf.focus_reactive){
        widget->border.box = down->box;
        widget->border.has_box = !widget->layout->focus.hidden;
        down->box.x -= REACTIVE_MARGIN;
        down->box.y -= REACTIVE_MARGIN;
        down->box.w += 2. * REACTIVE_MARGIN;
        down->box.h += 2. * REACTIVE_MARGIN;
        widget->border.lit = is_near(widget);
        widget->border.light_x = widget->layout->cursor_x - down->box.x;
        widget->border.light_y = widget->layout->cursor_y - down->box.y;
    }
    update_primitive(widget);
}

struct target {
    struct newm_down box;
    bool hidden;
};

static struct target get_target(struct newm_layout* layout, const struct newm_state* state){
    struct target target = { .box = newm_down_default, .hidden = true };
    target.box.corner_radius = conf.view_corner_radius;
    struct newm_view* view = newm_view_find(layout, layout->focus.view);
    if(!view) return target;
    newm_view_reduce(view, state, &target.box);
    target.box.z_index -= .0005; // Above the blur of the window, which does not have to be repeated then
    target.hidden = target.box.is_fullscreen;
    return target;
}

static struct target get_current(const struct newm_layout* layout){
    return (struct target){ layout->focus.box, layout->focus.hidden };
}

static void set_target(struct newm_layout* layout, const struct target* target){
    layout->focus.box = target->box;
    layout->focus.hidden = target->hidden;
    struct newm_widget* border;
    wl_list_for_each(border, &layout->borders, group_link) border->border.radius = target->box.corner_radius + conf.focus_distance;
}

static struct newm_down place(const struct newm_widget* widget, const struct target* target, double opacity){
    struct newm_down down = newm_down_default;
    const struct newm_output* output = newm_layout_output(widget->layout, widget->output);
    const struct newm_box* box = &target->box.logical_box, *ws = &target->box.workspace;
    double distance = conf.focus_distance;
    down.opacity = opacity;

    bool elsewhere = target->box.has_workspace && (output->x + output->width <= ws->x || output->y + output->height <= ws->y ||
            ws->x + ws->w <= output->x || ws->y + ws->h <= output->y);
    if(target->hidden || elsewhere || box->w <= 0. || box->h <= 0.){
        distance += widget->border.radius;
        down.box = (struct newm_box){ output->x - distance, output->y - distance, output->width + 2. * distance, output->height + 2. * distance };
        return down;
    }
    down.z_index = target->box.z_index;
    down.box = (struct newm_box){ box->x - distance, box->y - distance, box->w + 2. * distance, box->h + 2. * distance };
    return down;
}

static bool reduce_border(struct newm_widget* widget, const struct newm_state* state, struct newm_down* down){
    struct target target = get_current(widget->layout);
    *down = place(widget, &target, 1.);
    return true;
}

static void animate(struct newm_layout* layout, const struct target* from, double from_opacity, const struct target* to, double to_opacity, double duration){
    const struct newm_view* view = newm_view_find(layout, layout->focus.view);
    double d = conf.focus_distance;
    struct newm_box margins = { d, d, d, d };
    bool follows = view && newm_view_is_tiled(view, layout->state);

    struct newm_widget* border;
    wl_list_for_each(border, &layout->borders, group_link){
        struct newm_down current = place(border, from, from_opacity), next = place(border, to, to_opacity);
        struct newm_interpolation interpolation = newm_interpolate_widget(layout, border->output, &current, &next, follows ? &margins : NULL, true);
        newm_anim_start(layout, &border->anim, &interpolation, max(.01, duration));
    }
    newm_layout_request_frame();
    newm_layout_schedule_tick(layout, 1. / 30.);
}

void newm_focus_setup(struct newm_layout* layout){
    newm_widgets_destroy(&layout->borders);
    for(size_t i=0; i<layout->n_outputs && conf.focus_enabled; i++){
        newm_widget_create(layout, layout->outputs[i].key, false, &layout->borders, reduce_border)->post = finish_frame;
    }
    newm_focus_damage(layout);
}

void newm_focus_damage(struct newm_layout* layout){
    struct target target = get_target(layout, layout->state);
    set_target(layout, &target);
    struct newm_widget* border;
    wl_list_for_each(border, &layout->borders, group_link) border->damaged = true;
}

void newm_focus_update(struct newm_layout* layout, struct newm_view* view, const struct newm_state* to){
    if(layout->focus.view == view->id) return;

    if(has_gradient() && conf.focus_turn != 0. && conf.focus_turn_time > 0.){
        layout->focus.turned = get_angle(layout) - conf.focus_angle - layout->focus.loop_angle;
        layout->focus.turn_started = newm_now();
    }

    struct target before = get_current(layout);
    layout->focus.view = view->id;
    struct target target = get_target(layout, to ? to : layout->state);
    set_target(layout, &target);
    if(to) layout->focus.skip_animate = true;
    if(to || conf.focus_animate_on_change) animate(layout, &before, 1., &target, 1., conf.focus_anim_time);
    else newm_focus_damage(layout);
}

void newm_focus_clear(struct newm_layout* layout){
    struct target before = get_current(layout);
    layout->focus.view = 0;
    layout->focus.skip_animate = true;
    struct target target = get_target(layout, layout->state);
    set_target(layout, &target);
    animate(layout, &before, 1., &target, 1., conf.focus_anim_time);
}

void newm_focus_animate(struct newm_layout* layout, const struct newm_state* from, const struct newm_state* to, double duration){
    if(layout->focus.skip_animate){
        layout->focus.skip_animate = false;
        return;
    }
    if(!newm_view_find(layout, layout->focus.view)) return;
    struct target before = get_target(layout, from), after = get_target(layout, to);
    set_target(layout, &after);
    animate(layout, &before, from->background_opacity, &after, to->background_opacity, duration);
}

/* newm_focus_tick takes care of the last movement if they come too fast */
void newm_focus_motion(struct newm_layout* layout){
    if(!conf.focus_reactive || newm_layout_is_locked(layout)) return;
    bool changes = false;
    struct newm_widget* border;
    wl_list_for_each(border, &layout->borders, group_link){
        if(!border->border.lit && !is_near(border)) continue;
        border->damaged = true;
        changes = true;
    }
    if(!changes) return;

    double now = newm_now();
    if(now - layout->focus.light_updated >= LIGHT_INTERVAL){
        layout->focus.light_updated = now;
        newm_layout_request_frame();
    }else{
        layout->focus.light_pending = true;
        newm_layout_schedule_tick(layout, LIGHT_INTERVAL);
    }
}

bool newm_focus_loops(struct newm_layout* layout){
    return conf.focus_loop && has_gradient() && layout->focus.view && !layout->focus.hidden && !wl_list_empty(&layout->borders) &&
        !newm_layout_is_locked(layout) && wm_layout_is_on(get_wm()->server->wm_layout);
}

double newm_focus_tick(struct newm_layout* layout){
    if(layout->focus.light_pending){
        layout->focus.light_pending = false;
        newm_layout_request_frame();
    }
    double now = newm_now();
    bool animated = false;
    struct newm_widget* border;
    wl_list_for_each(border, &layout->borders, group_link) animated |= border->anim.active;
    /* Frames only follow from changes, make sure it does not get stuck if there is hardly any */
    if(animated) newm_layout_request_frame();
    if(!newm_focus_loops(layout)) return animated ? NEWM_TICK : 0.;

    /* After a break it carries on from where it has been */
    double period = fabs(conf.focus_loop_time) >= .5 ? conf.focus_loop_time : 6.;
    layout->focus.loop_angle = fmod(layout->focus.loop_angle + 360. * min(.1, now - layout->focus.looped) / period, 360.);
    layout->focus.looped = now;
    bool pending = false;
    wl_list_for_each(border, &layout->borders, group_link) if(!turn(border)) border->damaged = pending = true;
    if(pending) newm_layout_request_frame();
    return animated ? NEWM_TICK : loop_interval(period);
}
