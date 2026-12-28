#include <math.h>
#include <string.h>
#include <wlr/util/log.h>

#include "layout.h"
#include "minmax.h"

/* Whatever is in front in the direction of the movement follows this much later, see squash */
#define FRONT_LAG .12
#define FRAME (1. / 120.)

const struct newm_down newm_down_default = {
    .mask = { -1., -1., -1., -1. },
    .opacity = 1.,
    .fixed_output = -1,
    .floating = -1,
    .width = -1,
    .height = -1
};

static double clamp(double x){
    return min(1., max(0., x));
}

static double mix(double from, double to, double at){
    return from + (to - from) * at;
}

/*
 * Easing: Progress of an animation over time, both from 0 to 1
 */
double newm_ease_out(double x){
    return 1. - pow(1. - x, 3.);
}

/* Starts at rest, picks up speed, and settles after overshooting - the less damping, the more */
static double damped_spring(double x, double damping, double frequency){
    double a = damping * frequency, w = frequency * sqrt(1. - damping * damping);
    double remaining = exp(-a * x) * (cos(w * x) + a / w * sin(w * x));
    /* A spring never really comes to rest, but we have to be there in the end */
    return 1. - remaining * (1. - pow(x, 6.));
}

static double snappy(double x){ return damped_spring(x, .75, 11.); }
static double jelly(double x){ return damped_spring(x, .68, 9.); }
static double linear(double x){ return x; }
static double ease_in_out(double x){ return x * x * (3. - 2. * x); }
static double spring(double x){ return 1. + 2.2 * pow(x - 1., 3.) + 1.2 * pow(x - 1., 2.); }

static double bezier_at(double t, double p1, double p2){
    return 3. * (1. - t) * (1. - t) * t * p1 + 3. * (1. - t) * t * t * p2 + t * t * t;
}

static double bezier[4];

static double cubic_bezier(double x){
    double lower = 0., upper = 1.;
    for(int i=0; i<16; i++){
        double t = (lower + upper) / 2.;
        if(bezier_at(t, bezier[0], bezier[2]) < x) lower = t;
        else upper = t;
    }
    return bezier_at((lower + upper) / 2., bezier[1], bezier[3]);
}

static double custom(double x){
    struct newm_value* argument = newm_number(x);
    struct newm_value* result = newm_call(conf.anim_curve, 1, &argument);
    double y = newm_to_number(result, x);
    newm_unref(argument);
    newm_unref(result);
    return y;
}

static const struct { const char* name; double (*ease)(double); } easings[] = {
    { "snappy", snappy }, { "jelly", jelly }, { "linear", linear },
    { "ease-out", newm_ease_out }, { "ease-in-out", ease_in_out }, { "spring", spring }
};

static double (*easing)(double) = snappy;

/* All objects of a frame are at the same point in time, usually that is only two different values */
#define N_CACHED 4
static struct { double x, y; } cached[N_CACHED];
static unsigned next_cached;

void newm_easing_reset(void){
    for(size_t i=0; i<N_CACHED; i++) cached[i].x = NAN;

    easing = snappy;
    if(!conf.anim_curve) return;
    if(newm_type(conf.anim_curve) == NEWM_FUNCTION){
        easing = custom;
        return;
    }
    if(newm_length(conf.anim_curve) == 4){
        for(size_t i=0; i<4; i++) bezier[i] = newm_to_number(newm_at(conf.anim_curve, i), 0.);
        /* Only monotonous for these */
        bezier[0] = clamp(bezier[0]);
        bezier[2] = clamp(bezier[2]);
        easing = cubic_bezier;
        return;
    }
    const char* name = newm_to_string(conf.anim_curve, "");
    for(size_t i=0; i<sizeof(easings) / sizeof(easings[0]); i++){
        if(strcmp(name, easings[i].name)) continue;
        easing = easings[i].ease;
        return;
    }
    wlr_log(WLR_ERROR, "Config: Unknown anim_curve, expected snappy, jelly, linear, ease-out, ease-in-out, spring, four numbers or a function");
}

static double ease(double x){
    /* Never miss the ends, whatever the function does */
    if(x <= 0. || x >= 1.) return x;
    for(size_t i=0; i<N_CACHED; i++) if(cached[i].x == x) return cached[i].y;
    double y = easing(x);
    cached[next_cached].x = x;
    cached[next_cached].y = y;
    next_cached = (next_cached + 1) % N_CACHED;
    return y;
}

/*
 * Camera
 */
static double camera_ease(double x){
    /* Unhurried at both ends, there has to be time to pull back */
    return x * x * x * (x * (6. * x - 15.) + 10.);
}

static double camera_scale(const struct newm_interpolation* interpolation, double at){
    double scale = 1. - (1. - interpolation->camera.min_scale) * sin(M_PI * clamp(at));
    return interpolation->depth > 0. ? 1. - .035 * interpolation->depth * min(1., 2. * (1. - scale)) : scale;
}

static struct newm_box camera_apply(const struct newm_camera* camera, struct newm_box box, double scale){
    double x = camera->area.x + camera->area.w / 2., y = camera->area.y + camera->area.h / 2.;
    return (struct newm_box){ x + (box.x - x) * scale, y + (box.y - y) * scale, box.w * scale, box.h * scale };
}

void newm_camera_moves(struct newm_layout* layout, const struct newm_state* from, const struct newm_state* to){
    for(size_t i=0; i<layout->n_workspaces; i++){
        struct newm_workspace* ws = &layout->workspaces[i];
        ws->camera.active = false;
        if(!conf.camera_enabled || ws->prevent_anim || !from || !to) continue;

        const struct newm_ws_state* old = newm_state_workspace(from, ws->handle), *new = newm_state_workspace(to, ws->handle);
        if(!old || !new || old->overview || new->overview) continue;

        /* Distance of the centers, in screens - zooming in or out at the same time is a movement of its own */
        double size = max(old->size, new->size);
        double distance = hypot(new->i + new->size / 2. - old->i - old->size / 2., new->j + new->size / 2. - old->j - old->size / 2.) / size;
        if(distance <= 1.01) continue;
        ws->camera = (struct newm_camera){
            .active = true,
            .area = { ws->x, ws->y, ws->width, ws->height },
            .min_scale = max(conf.camera_min_scale, 1. / (1. + conf.camera_strength * (distance - 1.))),
            .duration_factor = 1. + conf.camera_slowdown * log2(distance) * 2.
        };
    }
}

static struct newm_camera find_camera(struct newm_layout* layout, double x, double y){
    for(size_t i=0; i<layout->n_workspaces; i++){
        const struct newm_camera* camera = &layout->workspaces[i].camera;
        const struct newm_box* area = &camera->area;
        if(camera->active && area->x <= x && x < area->x + area->w && area->y <= y && y < area->y + area->h) return *camera;
    }
    return (struct newm_camera){ 0 };
}

/*
 * Interpolation
 */
static bool prevents_anim(struct newm_layout* layout, struct newm_box box){
    for(size_t i=0; i<layout->n_workspaces; i++){
        const struct newm_workspace* ws = &layout->workspaces[i];
        if(ws->prevent_anim && ws->x <= box.x && box.x + box.w <= ws->x + ws->width && ws->y <= box.y && box.y + box.h <= ws->y + ws->height) return true;
    }
    return false;
}

static bool is_outside(const struct newm_down* down){
    const struct newm_box* box = &down->box, *ws = &down->workspace;
    return down->has_workspace && (box->x + box->w - 1. < ws->x || box->y + box->h - 1. < ws->y ||
            ws->x + ws->w - 1. < box->x || ws->y + ws->h - 1. < box->y);
}

struct newm_interpolation newm_interpolate_view(struct newm_layout* layout, const struct newm_down* from, const struct newm_down* to){
    struct newm_interpolation result = {
        .from = *from,
        .to = *to,
        .is_view = true,
        .squash = from->floating != 1 && to->floating != 1 ? conf.anim_squash : 0.,
        .size_adjustment = conf.size_adjustment
    };
    if(to->has_workspace && to->floating != 1) result.camera = find_camera(layout, to->workspace.x, to->workspace.y);

    /* Both at once */
    result.to.has_workspace = from->has_workspace && to->has_workspace;
    if(result.to.has_workspace){
        const struct newm_box* a = &from->workspace, *b = &to->workspace;
        double x = min(a->x, b->x), y = min(a->y, b->y);
        result.to.workspace = (struct newm_box){ x, y, max(a->x + a->w, b->x + b->w) - x, max(a->y + a->h, b->y + b->h) - y };
        result.skip = prevents_anim(layout, result.to.workspace);
    }

    /*
     * If the window is not visible in the beginning trigger the (expensive) change of its size right away,
     * if it is not visible in the end only afterwards
     */
    if(is_outside(from)) result.size_adjustment = 0.;
    if(is_outside(to)) result.size_adjustment = .99;
    return result;
}

struct newm_interpolation newm_interpolate_widget(struct newm_layout* layout, int output, const struct newm_down* from, const struct newm_down* to,
        const struct newm_box* margins, bool squash){
    struct newm_interpolation result = { .from = *from, .to = *to, .squash = margins && squash ? conf.anim_squash : 0. };
    const struct newm_output* on = newm_layout_output(layout, output);
    if(margins){
        result.margins = *margins;
        if(to->has_workspace) result.camera = find_camera(layout, to->workspace.x, to->workspace.y);
        else if(on) result.camera = find_camera(layout, on->x, on->y);
    }
    if(on) result.skip = prevents_anim(layout, (struct newm_box){ on->x, on->y, on->width, on->height });
    return result;
}

/*
 * Windows are squashed in the direction they move to: The edge in front follows a bit later than the one in the back. That way
 * round they never get into the way of their neighbours
 */
static void squash(double from, double from_extent, double to, double to_extent, double at, double front_at, double limit, double* position, double* extent){
    double low = mix(from, to, at), high = low + mix(from_extent, to_extent, at);
    double d_low = to - from, d_high = d_low + to_extent - from_extent;
    double max = limit * (high - low);
    if(max >= .5 && d_low * d_high > 0.){
        if(d_high > 0.) high += max * tanh(d_high * (front_at - at) / max);
        else low += max * tanh(d_low * (front_at - at) / max);
    }
    *position = low;
    *extent = high - low;
}

static struct newm_box mix_box(const struct newm_box* from, const struct newm_box* to, double at){
    return (struct newm_box){ mix(from->x, to->x, at), mix(from->y, to->y, at), mix(from->w, to->w, at), mix(from->h, to->h, at) };
}

/* What is visible of the surface is the actual window, everything else has to follow */
static void squash_view(double* box, double* box_extent, double* mask, double* mask_extent, double from, double from_extent, double to, double to_extent,
        double at, double front_at, double limit){
    double position, extent;
    if(*mask_extent <= 0.) return;
    squash(from, from_extent, to, to_extent, at, front_at, limit, &position, &extent);
    double scale = extent / *mask_extent;
    *box = position - *mask * scale;
    *box_extent *= scale;
    *mask *= scale;
    *mask_extent *= scale;
}

static struct newm_down interpolate(const struct newm_interpolation* ip, double at, double front_at){
    if(ip->skip) at = front_at = 1.;

    /* Curves might overshoot, this only makes sense for the position */
    double pos = at;
    at = clamp(at);

    const struct newm_down* from = &ip->from, *to = &ip->to;
    struct newm_down result = *to;
    result.box = mix_box(&from->box, &to->box, pos);
    result.z_index = at > .5 ? to->z_index : from->z_index;
    result.opacity = mix(from->opacity, to->opacity, at);
    result.lock_enabled = from->lock_enabled;

    double scale = ip->camera.active ? camera_scale(ip, at) : 1.;
    result.corner_radius = mix(from->corner_radius, to->corner_radius, at) * scale;

    if(ip->is_view){
        struct newm_box* box = &result.box, *mask = &result.mask;
        *mask = mix_box(&from->mask, &to->mask, pos);
        if(ip->squash > 0.){
            squash_view(&box->x, &box->w, &mask->x, &mask->w, from->box.x + from->mask.x, from->mask.w, to->box.x + to->mask.x, to->mask.w,
                    pos, front_at, ip->squash);
            squash_view(&box->y, &box->h, &mask->y, &mask->h, from->box.y + from->mask.y, from->mask.h, to->box.y + to->mask.y, to->mask.h,
                    pos, front_at, ip->squash);
        }
        if(ip->camera.active){
            *box = camera_apply(&ip->camera, *box, scale);
            *mask = (struct newm_box){ mask->x * scale, mask->y * scale, mask->w * scale, mask->h * scale };
        }

        const struct newm_down* size = at > ip->size_adjustment ? to : from;
        result.width = size->width;
        result.height = size->height;
        result.floating = size->floating;
        result.fixed_output = size->fixed_output;
        return result;
    }

    result.has_workspace = from->has_workspace && to->has_workspace;
    if(result.has_workspace) result.workspace = mix_box(&from->workspace, &to->workspace, at);
    if(ip->squash > 0.){
        squash(from->box.x, from->box.w, to->box.x, to->box.w, pos, front_at, ip->squash, &result.box.x, &result.box.w);
        squash(from->box.y, from->box.h, to->box.y, to->box.h, pos, front_at, ip->squash, &result.box.y, &result.box.h);
    }
    if(ip->camera.active){
        const struct newm_box* m = &ip->margins;
        struct newm_box inner = { result.box.x + m->x, result.box.y + m->y, result.box.w - m->x - m->w, result.box.h - m->y - m->h };
        inner = camera_apply(&ip->camera, inner, scale);
        result.box = (struct newm_box){ inner.x - m->x, inner.y - m->y, inner.w + m->x + m->w, inner.h + m->y + m->h };
        result.opacity = max(result.opacity, ip->show_in_camera * min(1., 4. * (1. - scale)));
    }
    return result;
}

/*
 * Animations
 */
static struct newm_down at_progress(const struct newm_interpolation* interpolation, double progress){
    double front = max(0., progress - FRONT_LAG) / (1. - FRONT_LAG);
    if(interpolation->camera.active) return interpolate(interpolation, camera_ease(progress), camera_ease(front));
    return interpolate(interpolation, ease(progress), interpolation->squash > 0. ? ease(front) : 0.);
}

static void start_from(struct newm_interpolation* interpolation, const struct newm_down* displayed){
    interpolation->from.box = displayed->box;
    interpolation->from.mask = displayed->mask;
    interpolation->from.corner_radius = displayed->corner_radius;
    interpolation->from.opacity = displayed->opacity;
    interpolation->interrupted = true;
}

void newm_anim_start(struct newm_layout* layout, struct newm_anim* anim, const struct newm_interpolation* interpolation, double duration){
    struct newm_interpolation next = *interpolation;
    if(anim->active){
        double progress = anim->frame > 0 ? clamp((anim->last - anim->started) / anim->duration) : 0.;
        struct newm_down displayed = at_progress(&anim->interpolation, progress);
        start_from(&next, &displayed);
    }else if(layout->start_from_display && anim->has_displayed){
        start_from(&next, &anim->displayed);
    }
    anim->interpolation = next;
    anim->duration = duration;
    anim->frame = 0;
    anim->active = true;
}

void newm_anim_replace(struct newm_anim* anim, struct newm_interpolation* interpolation){
    if(!anim->active) return;
    const struct newm_interpolation* previous = &anim->interpolation;
    interpolation->camera = previous->camera;
    if(previous->interrupted){
        interpolation->interrupted = true;
        interpolation->from.corner_radius = previous->from.corner_radius;
        interpolation->from.opacity = previous->from.opacity;

        /* The actual window stays where it was, but its place within the surface is a different one now */
        struct newm_box box = previous->from.box, mask = previous->from.mask;
        struct newm_box* new_box = &interpolation->from.box, *new_mask = &interpolation->from.mask;
        if(mask.w > 0. && mask.h > 0. && new_mask->w > 0. && new_mask->h > 0.){
            double x_scale = mask.w / new_mask->w, y_scale = mask.h / new_mask->h;
            *new_mask = (struct newm_box){ new_mask->x * x_scale, new_mask->y * y_scale, mask.w, mask.h };
            *new_box = (struct newm_box){ box.x + mask.x - new_mask->x, box.y + mask.y - new_mask->y, new_box->w * x_scale, new_box->h * y_scale };
        }
    }
    anim->interpolation = *interpolation;
}

void newm_anim_flush(struct newm_anim* anim){
    anim->active = false;
}

struct newm_down newm_anim_frame(struct newm_layout* layout, struct newm_anim* anim){
    if(anim->frame++ == 0) anim->started = layout->now - FRAME;
    anim->last = layout->now;
    anim->displayed = at_progress(&anim->interpolation, clamp((layout->now - anim->started) / anim->duration));
    anim->has_displayed = true;
    return anim->displayed;
}
