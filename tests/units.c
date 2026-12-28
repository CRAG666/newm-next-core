/* What is to be calculated only, without a display */
#include <math.h>
#include <stdio.h>
#include <stdlib.h>

#include "wm/wm_late.h"
#include "wm/wm_output.h"

#define CHECK(condition, ...) do{ if(!(condition)){ fprintf(stderr, __VA_ARGS__); fputc('\n', stderr); exit(EXIT_FAILURE); } }while(0)

static void test_scale(void){
    static const struct { int width, height, physical_width, physical_height; double scale; } displays[] = {
        { 1920, 1080, 344, 194, 1. }, // 15.6"
        { 1920, 1080, 294, 165, 1.25 }, // 13.3"
        { 2880, 1800, 302, 189, 1.8 }, // 14"
        { 2256, 1504, 285, 190, 188. / 120. }, // 13.5"
        { 3840, 2160, 344, 194, 2. },
        { 2560, 1440, 597, 336, 1. }, // 27"
        { 3840, 2160, 597, 336, 1.5 },
        { 3840, 2160, 708, 399, 1.25 }, // 32"
        { 5120, 2880, 597, 336, 2. },
        { 7680, 4320, 708, 399, 2.5 },
        { 3440, 1440, 800, 335, 1. },
        { 2160, 3840, 336, 597, 1.5 },
        { 3840, 2160, 1210, 680, 1. }, // A television
        { 1280, 800, 60, 38, 1.6 }, // Tiny, still has to be useful
        { 3840, 2160, 160, 90, 1. }, // An aspect ratio
        { 1920, 1280, 0, 0, 1. },
    };
    for(size_t i=0; i<sizeof(displays) / sizeof(displays[0]); i++){
        double scale = wm_output_automatic_scale(displays[i].width, displays[i].height, displays[i].physical_width, displays[i].physical_height);
        CHECK(fabs(scale - displays[i].scale) < 1e-6, "%dx%d in %dx%dmm: %f instead of %f", displays[i].width, displays[i].height,
            displays[i].physical_width, displays[i].physical_height, scale, displays[i].scale);
        double width = displays[i].width / scale, height = displays[i].height / scale;
        CHECK(fabs(width - round(width)) < 1e-6 && fabs(height - round(height)) < 1e-6, "%fx%f is not a whole size", width, height);
    }
}

/* A display with a constant refresh rate, frames are drawn all the time. Returns the average latency, and counts those which were late */
static double simulate(double refresh, double duration, double spike, int* missed){
    struct wm_late late = { 0 };
    double vblank = 1000., latency = 0.;
    const int n = 2000;
    *missed = 0;
    for(int i=0; i<n; i++){
        double drawn_at = vblank + .2;
        drawn_at += floor(wm_late_delay(&late, drawn_at)); // Timers are in ms
        double takes = i % 500 == 250 ? spike : duration;
        double next = vblank + refresh * ceil((drawn_at + takes - vblank) / refresh);
        if(next > vblank + 1.5 * refresh) ++*missed;
        latency += next - drawn_at;
        vblank = next;
        wm_late_presented(&late, vblank, refresh, takes);
    }
    return latency / n;
}

static void test_late(void){
    int missed;
    double latency = simulate(1000. / 60., 2., 2., &missed);
    CHECK(missed == 0 && latency < 6., "60Hz: %f ms, %d late", latency, missed);
    latency = simulate(1000. / 144., 2., 2., &missed);
    CHECK(missed == 0 && latency < 5., "144Hz: %f ms, %d late", latency, missed);
    latency = simulate(1000. / 60., 2., 12., &missed);
    CHECK(missed <= 4, "Spikes: %f ms, %d late", latency, missed);
    simulate(1000. / 60., 16., 16., &missed);
    CHECK(missed == 0, "Slow: %d late", missed);

    struct wm_late unknown = { .margin = 0. };
    CHECK(wm_late_delay(&unknown, 5.) == 0., "Waits without knowing the display");
    struct wm_late idle = { .presented = 0., .refresh = 16., .duration = 1. };
    CHECK(wm_late_delay(&idle, 5000.) == 0., "Waits after having been idle");
}

int main(void){
    test_scale();
    test_late();
    return EXIT_SUCCESS;
}
