#pragma once

#include <stdbool.h>

/*
 * How long to wait before a frame is drawn, so that it shows what is current shortly before it is displayed. In ms, a
 * prediction out of the frames before
 */
struct wm_late {
    double presented, refresh; // The last frame, and the time in between two of them. 0 if not known
    double target; // When the next one is to be displayed, 0 if it does not matter
    double duration; // To draw a frame, 0 if not known
    double margin; // In addition, for what is not measured
};

/* A frame has been displayed, duration is 0 if it is not known */
void wm_late_presented(struct wm_late* late, double at, double refresh, double duration);

/* 0 to draw right now */
double wm_late_delay(struct wm_late* late, double now);
