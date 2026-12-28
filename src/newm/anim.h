#ifndef NEWM_ANIM_H
#define NEWM_ANIM_H

#include <stdbool.h>
#include <stddef.h>

struct newm_state;
struct newm_workspace;
struct newm_layout;

struct newm_box { double x, y, w, h; };

/* How a window or widget is displayed */
struct newm_down {
    double z_index;
    struct newm_box box, mask;
    double opacity, corner_radius;
    bool lock_enabled;
    bool has_workspace;
    struct newm_box workspace;
    int fixed_output; // Key, -1 for none

    /* Only windows */
    bool accepts_input;
    int floating; // -1 to leave it as it is
    int width, height; // To be requested, -1 for none
    struct newm_box logical_box; // Of the actual window, without e.g. shadows drawn by the client
    bool is_fullscreen;
};

extern const struct newm_down newm_down_default;

/* Moving to a place further away on the wall: The camera pulls back, flies over what is in between, and dives in again */
struct newm_camera {
    bool active;
    struct newm_box area;
    double min_scale;
    double duration_factor;
};

struct newm_interpolation {
    struct newm_down from, to;
    bool is_view;
    bool skip; // Animations are disabled on this output
    bool interrupted;
    double squash;
    double size_adjustment; // Progress at which windows are asked for the new size
    struct newm_camera camera;
    double depth; // Of the background, which is less affected by the camera. 0 for everything else
    struct newm_box margins; // Widgets following a window, how much larger they are: left, top, right, bottom
    double show_in_camera; // Opacity at the furthest point of a camera movement
};

struct newm_anim {
    bool active;
    struct newm_interpolation interpolation;
    double started, duration, last; // Seconds
    unsigned frame;
    bool has_displayed;
    struct newm_down displayed;
};

double newm_ease_out(double x);
void newm_easing_reset(void); // After the configuration has changed

void newm_camera_moves(struct newm_layout* layout, const struct newm_state* from, const struct newm_state* to);

struct newm_interpolation newm_interpolate_view(struct newm_layout* layout, const struct newm_down* from, const struct newm_down* to);
/* margins: NULL if it does not follow a tiled window */
struct newm_interpolation newm_interpolate_widget(struct newm_layout* layout, int output, const struct newm_down* from, const struct newm_down* to,
        const struct newm_box* margins, bool squash);

/* Carries on from what is displayed right now if there is an animation in progress */
void newm_anim_start(struct newm_layout* layout, struct newm_anim* anim, const struct newm_interpolation* interpolation, double duration);
/* Different states, the same timing */
void newm_anim_replace(struct newm_anim* anim, struct newm_interpolation* interpolation);
void newm_anim_flush(struct newm_anim* anim);
/* Only valid if active */
struct newm_down newm_anim_frame(struct newm_layout* layout, struct newm_anim* anim);

#endif
