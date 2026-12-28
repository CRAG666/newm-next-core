#ifndef NEWM_GESTURE_H
#define NEWM_GESTURE_H

#include <stdbool.h>
#include <stdint.h>

struct newm_layout;
struct newm_evdev;
struct wl_event_source;

/* In progress, and wanted by an overlay. Owned by whoever notices it: "move-1", "swipe-2", .. "swipe-5" */
struct newm_gesture {
    char kind[16];
    bool has_values;
    double delta_x, delta_y; // Relative to the size of the touchpad
    double delta2_s;
};

/* NULL if nobody is interested */
struct newm_gesture* newm_gesture_start(struct newm_layout* layout, const char* kind);
void newm_gesture_end(struct newm_layout* layout, struct newm_gesture* gesture);

/* From the events of libinput, and optionally directly from the touchpad (newm_evdev) */
struct newm_gestures {
    struct newm_gesture* captured;
    struct wl_event_source* timer; // Moving the pointer and scrolling have no end
    struct newm_evdev* evdev; // Possibly NULL
};

void newm_gestures_setup(struct newm_layout* layout);
void newm_gestures_finish(struct newm_layout* layout);

/* All of them return whether clients should not get it */
bool newm_gestures_swipe_begin(struct newm_layout* layout, uint32_t fingers);
bool newm_gestures_swipe_update(struct newm_layout* layout, double dx, double dy);
bool newm_gestures_swipe_end(struct newm_layout* layout);
bool newm_gestures_motion(struct newm_layout* layout, double dx, double dy);
bool newm_gestures_axis(struct newm_layout* layout, bool horizontal, double delta);
/* Something has changed, one which has not been wanted before possibly is now */
void newm_gestures_reset(struct newm_layout* layout);

struct newm_evdev* newm_evdev_create(struct newm_layout* layout);
void newm_evdev_destroy(struct newm_evdev* evdev);
bool newm_evdev_has_touchpads(const struct newm_evdev* evdev);
bool newm_evdev_is_captured(const struct newm_evdev* evdev);
void newm_evdev_reset(struct newm_evdev* evdev);

/*
 * Follows a movement, attracted by whole numbers. In the end it knows which one it is going to be
 */
struct newm_grid {
    int x0, x1;
    bool allow_out_of_bounds; // As long as it has been in the beginning
    double overshoot, snap;
    int initial;
    bool started, has_speed;
    double last_x, last_t, last_output;
    double speed;
};

void newm_grid_init(struct newm_grid* grid, int x0, int x1, double initial, double overshoot, double snap);
double newm_grid_at(struct newm_grid* grid, double x, double now);
/* max_throw: How far momentum carries it, below 0 for the default. Returns the final position, duration is how long it takes to get there */
int newm_grid_final(struct newm_grid* grid, double max_throw, double* duration);

struct newm_hysteresis {
    double amount;
    int at;
};
int newm_hysteresis_at(struct newm_hysteresis* hysteresis, double value);

#endif
