/* What is to be calculated only, without a display */
#include <math.h>
#include <stdio.h>
#include <stdlib.h>

#include "../src/newm/state.h"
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

#define WALL_WIDTH 5
#define WALL_HEIGHT 4

static size_t fill_wall(struct newm_state* state){
    bool used[WALL_HEIGHT][WALL_WIDTH] = { 0 };
    for(int attempt=0; attempt<9; attempt++){
        int w = 1 + (rand() % 4 == 0), h = 1 + (rand() % 4 == 0), i = rand() % (WALL_WIDTH - w + 1), j = rand() % (WALL_HEIGHT - h + 1);
        if(used[j][i] || used[j][i + w - 1] || used[j + h - 1][i] || used[j + h - 1][i + w - 1]) continue;
        used[j][i] = used[j][i + w - 1] = used[j + h - 1][i] = used[j + h - 1][i + w - 1] = true;
        newm_state_set_view(state, &(struct newm_view_state){ .id = state->n_views + 1, .is_tiled = true, .i = i, .j = j, .w = w, .h = h, .stack_len = 1 });
    }
    return state->n_views;
}

/* Everything is where it was once the window is back, and nothing with the focus is hidden behind it */
static void test_pin(void){
    for(int seed=0; seed<5000; seed++){
        srand(seed);
        struct newm_state* state = newm_state_new();
        struct newm_ws_state* ws = newm_state_add_workspace(state, 0);
        ws->width = 1920.;
        ws->height = 1080.;
        ws->size = 1 + rand() % 3;
        size_t n = fill_wall(state);
        uint64_t pinned = 1 + rand() % n;
        newm_state_constrain(state, 0);
        struct newm_state* before = newm_state_copy(state);

        newm_state_pin(state, pinned, rand() % 2);
        newm_state_constrain(state, 0);
        for(int step=0; step<3; step++){
            uint64_t id = 1 + rand() % n;
            newm_state_focus(state, id);
            const struct newm_view_state* s = newm_state_view(state, id);
            double free = newm_state_columns(ws, ws->size).free;
            CHECK(id == pinned || (s->i >= ws->i && s->i + s->w <= ws->i + free && s->j >= ws->j && s->j + s->h <= ws->j + ws->size), "Wall %d: Not visible", seed);
            if(rand() % 2) newm_state_pin(state, pinned, rand() % 2);
            newm_state_set_overview(state, 0, true, 0);
            newm_state_set_overview(state, 0, false, 0);
            if(id == pinned) continue;
            newm_state_enter_fullscreen(state, id);
            newm_state_leave_fullscreen(state, 0, false);
        }
        newm_state_unpin(state, 0);
        newm_state_constrain(state, 0);

        for(size_t v=0; v<n; v++){
            const struct newm_view_state* a = &before->views[v], *b = &state->views[v], *a0 = before->views, *b0 = state->views;
            CHECK(b->i - b0->i == a->i - a0->i && b->j - b0->j == a->j - a0->j && a->w == b->w && a->h == b->h, "Wall %d: Not in its place", seed);
        }
        newm_state_free(before);
        newm_state_free(state);
    }
}

int main(void){
    test_scale();
    test_late();
    test_pin();
    return EXIT_SUCCESS;
}
