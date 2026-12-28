#include <ctype.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>
#include <wlr/util/log.h>
#include <xkbcommon/xkbcommon.h>

#include "layout.h"
#include "minmax.h"

/*
 * A label is the number of its window, its digits are the keys. All of them have the same length, so what has been typed is
 * the number itself, there is nothing to be searched for.
 */
#define DEFAULT_KEYS "asdfghjkl"
#define MAX_KEYS 64
#define MAX_LENGTH 32
#define GAP 6. // Between labels of stacked windows
#define MARGIN 1.1 // Around windows of the scratchpad, which are laid out next to the wall

struct newm_jump {
    uint64_t* views;
    size_t n;
    bool everything;
    struct newm_state* before;

    char keys[MAX_KEYS + 1];
    size_t n_keys, length;

    size_t n_typed, typed;
    size_t span; // Number of labels starting with what has been typed
    uint64_t chosen; // 0 if there is none
};

static void load_keys(struct newm_jump* jump, const char* keys){
    jump->n_keys = 0;
    for(; *keys && jump->n_keys < MAX_KEYS; keys++){
        char key = tolower((unsigned char)*keys);
        if(isgraph((unsigned char)key) && !memchr(jump->keys, key, jump->n_keys)) jump->keys[jump->n_keys++] = key;
    }
}

struct newm_jump* newm_jump_create(const uint64_t* views, size_t n, bool everything){
    struct newm_jump* jump = calloc(1, sizeof(struct newm_jump));
    if(!jump || !(jump->views = malloc(n * sizeof(uint64_t)))) abort();
    memcpy(jump->views, views, n * sizeof(uint64_t));
    jump->n = n;
    jump->everything = everything;

    load_keys(jump, conf.jump_keys);
    if(jump->n_keys < 2){
        wlr_log(WLR_ERROR, "Config: jump.keys needs at least two different characters");
        load_keys(jump, DEFAULT_KEYS);
    }
    jump->length = 1;
    jump->span = jump->n_keys;
    for(; jump->span < n; jump->span *= jump->n_keys) jump->length++;
    return jump;
}

void newm_jump_free(struct newm_jump* jump){
    if(!jump) return;
    newm_state_free(jump->before);
    free(jump->views);
    free(jump);
}

/*
 * Labels
 */
static bool is_possible(const struct newm_jump* jump, size_t index){
    size_t first = jump->typed * jump->span;
    return first <= index && index < first + jump->span;
}

/* In the middle of what is visible of the window */
static bool reduce_label(struct newm_widget* widget, const struct newm_state* state, struct newm_down* down){
    const struct newm_view_state* s = newm_state_view(state, widget->view->id);
    const struct newm_workspace* ws = s ? newm_layout_workspace(widget->layout, s->ws) : NULL;
    if(!ws) return false;
    struct newm_down view;
    newm_view_reduce(widget->view, state, &view);
    const struct newm_box* box = &view.logical_box;
    double x0 = max(box->x, (double)ws->x), x1 = min(box->x + box->w, (double)ws->x + ws->width);
    double y0 = max(box->y, (double)ws->y), y1 = min(box->y + box->h, (double)ws->y + ws->height);

    double w = widget->label.width, h = widget->label.height;
    double x = (x0 + x1 - w) / 2., y = (y0 + y1 - h) / 2.;
    if(s->is_tiled && s->stack_len > 1) x += (s->stack_pos - (s->stack_len - 1) / 2.) * (w + GAP);
    down->box = (struct newm_box){ x, y, w, h };
    down->z_index = 1500.;
    down->opacity = widget->label.shown && box->w > 0. ? state->background_opacity : 0.;
    down->has_workspace = true;
    down->workspace = (struct newm_box){ ws->x, ws->y, ws->width, ws->height };
    return true;
}

static void create_label(struct newm_layout* layout, const struct newm_jump* jump, size_t index){
    struct newm_view* view = newm_view_find(layout, jump->views[index]);
    const struct newm_view_state* s = view ? newm_state_view(layout->state, view->id) : NULL;
    if(!s) return;
    char text[MAX_LENGTH + 1] = { 0 };
    for(size_t i=jump->length, rest=index; i>0; i--, rest/=jump->n_keys) text[i - 1] = jump->keys[rest % jump->n_keys];

    struct newm_widget* label = newm_widget_create(layout, -1, false, &layout->labels, reduce_label);
    label->view = view;
    label->label.index = index;
    label->label.shown = true;
    struct newm_color text_color = newm_color(conf.jump_text_color, "#FFFFFFFF");
    newm_widget_label(label, text, conf.jump_font, conf.jump_font_size, conf.jump_radius, newm_color(conf.jump_color, "#19CEEBF0"),
            conf.jump_text_color ? &text_color : NULL, newm_layout_scale(layout, newm_layout_workspace(layout, s->ws)), &label->label.width, &label->label.height);
}

void newm_jump_animate(struct newm_layout* layout, const struct newm_state* from, const struct newm_state* to, double duration){
    struct newm_widget* label;
    wl_list_for_each(label, &layout->labels, group_link){
        struct newm_down current = newm_down_default, next = newm_down_default;
        if(!reduce_label(label, from, &current) || !reduce_label(label, to, &next)) continue;
        if(!label->anim.has_displayed) current.opacity = 0.;
        struct newm_interpolation interpolation = newm_interpolate_widget(layout, -1, &current, &next, NULL, false);
        newm_anim_start(layout, &label->anim, &interpolation, duration);
    }
}

/*
 * What is visible
 */
static bool is_visible(const struct newm_state* state, const struct newm_view_state* s){
    const struct newm_ws_state* ws = newm_state_workspace(state, s->ws);
    if(s->hidden) return false;
    if(ws->pinned == s->id) return !ws->fullscreen;
    struct newm_columns columns = newm_state_columns(ws, ws->size);
    double i = s->i, j = s->j, w = s->w, h = s->h;
    if(!s->is_tiled){
        i = s->float_i + s->float_w * columns.total / ws->width / 2.;
        j = s->float_j + s->float_h * ws->size / ws->height / 2.;
        w = h = 0.;
    }
    return ws->i <= i && i + w <= ws->i + columns.free && ws->j <= j && j + h <= ws->j + ws->size;
}

/* A grid to the right of everything else, each window has a whole screen for itself */
static void lay_out(struct newm_layout* layout, const struct newm_jump* jump, struct newm_state* state, size_t n_hidden){
    int ws = newm_layout_active_workspace(layout)->handle;
    newm_state_set_overview(state, ws, false, 0);
    newm_state_leave_fullscreen(state, ws, false);
    struct newm_ws_state* s = newm_state_workspace(state, ws);
    struct newm_columns columns = newm_state_columns(s, s->size);
    double size = s->size, i0 = ceil(newm_state_extent(state, ws).max_i) + 2., j0 = rint(s->j);
    size_t n_cols = ceil(sqrt(n_hidden)), n_rows = (n_hidden + n_cols - 1) / n_cols, at = 0;
    for(size_t v=0; v<jump->n; v++){
        struct newm_view_state* view = newm_state_view(state, jump->views[v]);
        if(!view || !view->hidden) continue;
        newm_state_move_view(state, jump->views[v], ws);
        view = newm_state_view(state, jump->views[v]);
        view->float_i = i0 + columns.total * (at % n_cols + (1. - view->float_w / s->width) / 2.);
        view->float_j = j0 + size * (at / n_cols + (1. - view->float_h / s->height) / 2.);
        view->hidden = false;
        at++;
    }

    newm_state_set_overview(state, ws, true, 0);
    s->loose = true;
    if(n_hidden < jump->n) return;
    s->size = MARGIN * size * n_cols + (columns.left + columns.right) * size / columns.total;
    s->i = i0 + (columns.total * n_cols - newm_state_columns(s, s->size).free) / 2.;
    s->j = j0 + (size * n_rows - s->size) / 2.;
}

void newm_jump_start(struct newm_layout* layout, struct newm_jump* jump){
    jump->before = newm_state_copy(layout->state);
    struct newm_state* state = newm_state_copy(layout->state);
    size_t n_hidden = 0;
    for(size_t v=0; v<jump->n; v++){
        const struct newm_view_state* s = newm_state_view(state, jump->views[v]);
        n_hidden += s && s->hidden;
    }
    if(n_hidden) lay_out(layout, jump, state, n_hidden);
    for(size_t v=0; v<jump->n && jump->everything; v++){
        const struct newm_view_state* s = newm_state_view(state, jump->views[v]);
        if(s && !newm_state_workspace(state, s->ws)->overview && !is_visible(state, s)) newm_state_set_overview(state, s->ws, true, 0);
    }

    for(size_t v=0; v<jump->n; v++) create_label(layout, jump, v);
    newm_animate_to(layout, state, conf.anim_time, NULL)->always = true;
}

static void destroy_hidden(struct newm_layout* layout){
    struct newm_widget* label, *tmp;
    wl_list_for_each_safe(label, tmp, &layout->labels, group_link) if(!label->label.shown) newm_widget_destroy(label);
}

void newm_jump_finish(struct newm_layout* layout, struct newm_jump* jump){
    struct newm_widget* label;
    wl_list_for_each(label, &layout->labels, group_link) label->label.shown = false;

    struct newm_state* state = jump->before;
    jump->before = NULL;
    struct newm_view* view = newm_view_find(layout, jump->chosen);
    const struct newm_view_state* s = view ? newm_state_view(state, view->id) : NULL;
    if(s){
        if(s->hidden) newm_scratchpad_show(view, state);
        else newm_state_set_overview(state, s->ws, false, 0);
        newm_state_focus(state, view->id);
        newm_focus_update(layout, view, state);
        newm_view_focus(view);
    }
    newm_animate_to(layout, state, conf.anim_time, destroy_hidden)->always = true;
}

/*
 * Input
 */
bool newm_jump_key(struct newm_layout* layout, struct newm_jump* jump, const char* keysym){
    uint32_t character = xkb_keysym_to_utf32(xkb_keysym_from_name(keysym, XKB_KEYSYM_NO_FLAGS));
    const char* key = character < 128 ? memchr(jump->keys, tolower(character), jump->n_keys) : NULL;
    if(!key) return true;

    jump->typed = jump->typed * jump->n_keys + (key - jump->keys);
    jump->span /= jump->n_keys;
    if(jump->typed * jump->span >= jump->n) return true;
    if(++jump->n_typed == jump->length){
        jump->chosen = jump->views[jump->typed];
        return true;
    }

    struct newm_widget* label;
    wl_list_for_each(label, &layout->labels, group_link){
        label->label.shown = is_possible(jump, label->label.index);
        label->damaged = true;
    }
    newm_layout_request_frame();
    return false;
}

bool newm_jump_button(struct newm_layout* layout, struct newm_jump* jump){
    double x = layout->cursor_x, y = layout->cursor_y, z_index = -INFINITY;
    const struct newm_widget* label;
    wl_list_for_each(label, &layout->labels, group_link){
        const struct newm_down* down = &label->view->down;
        const struct newm_box* box = &down->logical_box;
        if(x < box->x || box->x + box->w <= x || y < box->y || box->y + box->h <= y || down->z_index < z_index) continue;
        jump->chosen = label->view->id;
        z_index = down->z_index;
    }
    return true;
}

void newm_jump_forget_view(struct newm_layout* layout, uint64_t id){
    struct newm_widget* label, *tmp;
    wl_list_for_each_safe(label, tmp, &layout->labels, group_link) if(label->view->id == id) newm_widget_destroy(label);
}
