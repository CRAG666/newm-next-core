#define _GNU_SOURCE
/* What is to be calculated only, without a display */
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <wlr/types/wlr_keyboard.h>

#include "newm/newm.h"
#include "../ctl/toon.h"
#include "../src/newm/keys.h"
#include "../src/newm/layout.h"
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

static struct newm_state* create_wall(int seed, size_t* n){
    srand(seed);
    struct newm_state* state = newm_state_new();
    struct newm_ws_state* ws = newm_state_add_workspace(state, 0);
    ws->width = 1920.;
    ws->height = 1080.;
    ws->size = 1 + rand() % 3;
    *n = fill_wall(state);
    newm_state_constrain(state, 0);
    return state;
}

static bool is_visible(const struct newm_state* state, uint64_t id){
    const struct newm_ws_state* ws = newm_state_workspace(state, 0);
    const struct newm_view_state* s = newm_state_view(state, id);
    double free = newm_state_columns(ws, ws->size).free;
    return (s->w > free || (s->i >= ws->i && s->i + s->w <= ws->i + free)) && (s->h > ws->size || (s->j >= ws->j && s->j + s->h <= ws->j + ws->size));
}

/* An overview is only a glance, whatever else is looked at ends fullscreen, and nothing is left of it afterwards */
static void test_fullscreen(void){
    for(int seed=0; seed<5000; seed++){
        size_t n;
        struct newm_state* state = create_wall(seed, &n);
        uint64_t id = 1 + rand() % n, other = 1 + rand() % n;
        newm_state_look_at(state, id);
        if(rand() % 3 == 0) newm_state_pin(state, id, rand() % 2);
        newm_state_constrain(state, 0);
        struct newm_state* before = newm_state_copy(state);

        newm_state_enter_fullscreen(state, id);
        struct newm_state* fullscreen = newm_state_copy(state);
        CHECK(newm_state_workspace(state, 0)->before_fullscreen.view == id, "Wall %d: Something else is fullscreen", seed);
        newm_state_set_overview(state, 0, true, id);
        CHECK(!newm_state_workspace(state, 0)->fullscreen, "Wall %d: Fullscreen in the overview", seed);
        struct newm_state* overview = newm_state_copy(state);
        newm_state_settle(state, 0);
        CHECK(newm_state_equal(state, overview), "Wall %d: The overview has not been settled", seed);
        newm_state_set_overview(state, 0, false, id);
        CHECK(newm_state_equal(state, fullscreen), "Wall %d: Not back in fullscreen", seed);
        newm_state_leave_fullscreen(state, 0, false);
        CHECK(newm_state_equal(state, before), "Wall %d: Leaving fullscreen has changed something", seed);

        newm_state_enter_fullscreen(state, id);
        newm_state_look_at(state, other);
        struct newm_ws_state* ws = newm_state_workspace(state, 0);
        CHECK(ws->fullscreen == (ws->before_fullscreen.view != 0) && (!ws->fullscreen || ws->before_fullscreen.view == other), "Wall %d: Not the one looked at", seed);
        CHECK(ws->pinned == other || is_visible(state, other), "Wall %d: Not visible", seed);
        CHECK(ws->fullscreen || (!ws->cols.n && !ws->rows.n), "Wall %d: There is still room for a fullscreen window", seed);

        newm_state_leave_fullscreen(state, 0, false);
        newm_state_enter_fullscreen(state, id);
        ws = newm_state_workspace(state, 0);
        ws->i = newm_state_view(state, other)->i;
        ws->j = newm_state_view(state, other)->j;
        newm_state_leave_fullscreen(state, 0, true);
        CHECK(ws->pinned || (ws->i == newm_state_view(state, other)->i && ws->j == newm_state_view(state, other)->j), "Wall %d: Something else is visible", seed);

        newm_state_enter_fullscreen(state, id);
        newm_state_set_overview(state, 0, true, id);
        newm_state_remove_view(state, id);
        CHECK(!ws->before_overview.fullscreen && ws->size_origin == ws->before_overview.size, "Wall %d: It is gone", seed);
        newm_state_free(overview);
        newm_state_free(fullscreen);
        newm_state_free(before);
        newm_state_free(state);
    }
}

/* Its windows keep their arrangement next to those already there */
static void test_remove_workspace(void){
    for(int seed=0; seed<2000; seed++){
        size_t n;
        struct newm_state* state = create_wall(seed, &n);
        struct newm_ws_state* ws = newm_state_add_workspace(state, 1);
        ws->width = 1920.;
        ws->height = 1080.;
        ws->size = 1.;
        for(size_t v=0; v<n; v++){
            struct newm_view_state moved = state->views[v];
            moved.id += n;
            moved.ws = 1;
            newm_state_set_view(state, &moved);
        }
        newm_state_remove_workspace(state, 1);
        for(uint64_t id=1; id<=n; id++){
            const struct newm_view_state* s = newm_state_view(state, id), *moved = newm_state_view(state, id + n);
            const struct newm_view_state* s1 = newm_state_view(state, 1), *moved1 = newm_state_view(state, 1 + n);
            CHECK(moved->ws == 0 && moved->i - moved1->i == s->i - s1->i && moved->j - moved1->j == s->j - s1->j, "Wall %d: Not arranged as before", seed);
            for(uint64_t other=1; other<=n; other++) CHECK(newm_state_view(state, other)->i + newm_state_view(state, other)->w <= moved->i, "Wall %d: On top of each other", seed);
        }
        newm_state_free(state);
    }
}

static void test_separate(void){
    for(int seed=0; seed<20000; seed++){
        srand(seed);
        struct newm_unit at[12];
        struct newm_units units = { .at = at, .n = 1 + rand() % 12 };
        for(size_t u=0; u<units.n; u++){
            int x = rand() % 12, y = rand() % 6;
            at[u] = (struct newm_unit){ .x0 = x, .y0 = y, .x1 = x + 1 + rand() % 4, .y1 = y + 1 + rand() % 3 };
        }
        struct newm_unit* first = &at[rand() % units.n];
        newm_units_separate(&units, first);
        CHECK(!first->di && !first->dj, "Units %d: The first one has been moved", seed);
        for(size_t u=0; u<units.n; u++){
            CHECK(at[u].di >= 0 && at[u].dj >= 0, "Units %d: Moved back", seed);
            for(size_t o=0; o<u; o++) CHECK(at[u].x0 >= at[o].x1 || at[o].x0 >= at[u].x1 || at[u].y0 >= at[o].y1 || at[o].y0 >= at[u].y1, "Units %d: Overlap", seed);
        }
    }
}

static char pressed_bindings[64];

static struct newm_value* note_binding(void* data, size_t argc, struct newm_value* const* argv){
    strncat(pressed_bindings, data, sizeof(pressed_bindings) - strlen(pressed_bindings) - 1);
    strncat(pressed_bindings, ";", sizeof(pressed_bindings) - strlen(pressed_bindings) - 1);
    return NULL;
}

/* +L presses a modifier, -a releases a key */
static void type_keys(struct newm_keys* keys, const char* text){
    uint32_t modifiers = 0;
    char* copy = strdup(text), *rest = copy, *word;
    while((word = strsep(&rest, " "))){
        bool pressed = word[0] == '+';
        uint32_t modifier = word[1] == 'L' ? WLR_MODIFIER_LOGO : word[1] == 'S' ? WLR_MODIFIER_SHIFT : 0, last = modifiers;
        if(!modifier){
            newm_keys_key(keys, pressed, word + 1, modifiers, false);
            continue;
        }
        modifiers = pressed ? modifiers | modifier : modifiers & ~modifier;
        newm_keys_modifiers(keys, modifiers, last, false);
    }
    free(copy);
}

static void test_keys(void){
    static const char* const bindings[] = { "L-", "L-n", "L-h", "L-a n", "L-a d", "L-a N", "L-y 2 3", "L-s s" };
    static const struct { const char* keys, *expected; } cases[] = {
        { "+L -L", "L-;" },
        { "+L +n -n -L", "L-n;" },
        { "+L +a -a -L +n -n", "L-a n;" },
        { "+L +a -L -a +n -n", "L-a n;" },
        { "+L +a -a +n -n -L", "L-a n;" }, // Super is still held
        { "+L +a -L +n -a -n", "L-a n;" }, // The next key before the last one is released
        { "+L +a +n -a -n -L", "L-a n;" },
        { "+L +a +n -n -a -L", "L-a n;" },
        { "+L +a -a -L +S +n -n -S", "L-a N;" },
        { "+L +a -a +S +n -n -S -L", "L-a N;" },
        { "+L +y +2 -y +3 -2 -3 -L", "L-y 2 3;" },
        { "+L +s -s +s -s -L", "L-s s;" },
        { "+L +s -s -L +s -s", "L-s s;" },
        { "+L +a -L +n -a -n +n -n", "L-a n;" },
        { "+L +a -a -L +x -x +n -n", "" },
        { "+L +a -a +h -h -L", "L-h;" }, // Not a part of it
        { "+L +a -a -L +L -L", "L-;" },
        { "+L +a -a +n -n +n -n -L", "L-a n;L-n;" },
    };
    struct newm_value* list = newm_list();
    for(size_t i=0; i<sizeof(bindings) / sizeof(bindings[0]); i++){
        struct newm_value* binding = newm_list();
        newm_list_add(binding, newm_string(bindings[i]));
        newm_list_add(binding, newm_function(note_binding, NULL, (void*)bindings[i]));
        newm_list_add(list, binding);
    }
    struct newm_keys keys = { 0 };
    for(size_t i=0; i<sizeof(cases) / sizeof(cases[0]); i++){
        newm_keys_set(&keys, list);
        pressed_bindings[0] = '\0';
        type_keys(&keys, cases[i].keys);
        CHECK(!strcmp(pressed_bindings, cases[i].expected), "%s: Expected '%s', got '%s'", cases[i].keys, cases[i].expected, pressed_bindings);
    }
    newm_keys_finish(&keys);
    newm_unref(list);
}

static void test_toon(void){
    static const char* const cases[][2] = {
        { "[{\"id\":1,\"at\":{\"x\":1.50,\"y\":-0.0},\"name\":\"a b\"},{\"name\":\"c,d\",\"at\":{\"y\":1e6,\"x\":0.1},\"id\":null}]", "[2]{id,at{x,y},name}:\n  1,1.5,0,a b\n  null,0.1,1000000,\"c,d\"" },
        { "[{\"a\":[1,2],\"b\":{}},{\"a\":[]},{},[],[[1]],\"-\"]", "[6]:\n  - a[2]: 1,2\n    b:\n  - a: []\n  -\n  - [0]:\n  - [1]:\n    - [1]: 1\n  - \"-\"" },
        { "{\"x-y\":\"\",\"n\":\"05\",\"t\":\"true\",\"l\":\"a\\n\\\"\\u0001\",\"o\":{\"p\":[{\"q\":1}]}}", "\"x-y\": \"\"\nn: \"05\"\nt: \"true\"\nl: \"a\\n\\\"\\u0001\"\no:\n  p[1]{q}:\n    1" },
        { "{\"a\":{\"v\":1},\"b\":{\"v\":2}}", "[2:]{v}:\n  a: 1\n  b: 2" },
        { "[]", "[]" },
        { "{}", "" },
    };
    for(size_t i=0; i<sizeof(cases) / sizeof(cases[0]); i++){
        struct json_object* value = json_tokener_parse(cases[i][0]);
        char* toon = to_toon(value);
        CHECK(!strcmp(toon, cases[i][1]), "%s is\n%s\ninstead of\n%s", cases[i][0], toon, cases[i][1]);
        free(toon);
        json_object_put(value);
    }
}

/* Calculated in two ways, as in the middle of an animation and at its end */
static void test_snap(void){
    static const double scales[] = { 1., 1.25, 1.5, 2. };
    for(size_t i=0; i<sizeof(scales) / sizeof(scales[0]); i++){
        for(int pixel=-2000; pixel<2000; pixel++){
            double x = (pixel + .5) / scales[i];
            struct newm_box before = newm_snap((struct newm_box){ .x = x - 3e-13 }), after = newm_snap((struct newm_box){ .x = x + 3e-13 });
            CHECK(before.x == after.x && fabs(after.x - x) < 1e-9, "%.17g at scale %g is %.17g or %.17g", x, scales[i], before.x, after.x);
        }
    }
}

int main(void){
    test_snap();
    test_scale();
    test_toon();
    test_late();
    test_pin();
    test_fullscreen();
    test_remove_workspace();
    test_separate();
    test_keys();
    return EXIT_SUCCESS;
}
