#include <math.h>
#include <stdlib.h>
#include <string.h>

#include "config.h"
#include "state.h"
#include "minmax.h"

#define MIN_INDEX 16
#define EPSILON .01

static void* allocate(size_t n, size_t size){
    void* memory = calloc(n ? n : 1, size);
    if(!memory) abort();
    return memory;
}

/*
 * Index
 */
static size_t hash(const struct newm_state* state, uint64_t id){
    return (id * 0x9E3779B97F4A7C15ull >> 32) & (state->index_size - 1);
}

static void index_insert(struct newm_state* state, size_t position){
    size_t slot = hash(state, state->views[position].id);
    while(state->index[slot]) slot = (slot + 1) & (state->index_size - 1);
    state->index[slot] = position + 1;
}

static void index_rebuild(struct newm_state* state){
    size_t size = MIN_INDEX;
    while(size < 2 * (state->n_views + 1)) size *= 2;
    if(size > state->index_size){
        free(state->index);
        state->index = allocate(size, sizeof(uint32_t));
        state->index_size = size;
    }else{
        memset(state->index, 0, state->index_size * sizeof(uint32_t));
    }
    for(size_t i=0; i<state->n_views; i++) index_insert(state, i);
}

struct newm_view_state* newm_state_view(const struct newm_state* state, uint64_t id){
    for(size_t slot = hash(state, id); state->index[slot]; slot = (slot + 1) & (state->index_size - 1)){
        struct newm_view_state* view = &state->views[state->index[slot] - 1];
        if(view->id == id) return view;
    }
    return NULL;
}

/*
 * Lifetime
 */
struct newm_state* newm_state_new(void){
    struct newm_state* state = allocate(1, sizeof(struct newm_state));
    index_rebuild(state);
    return state;
}

static struct newm_lines lines_copy(struct newm_lines lines){
    struct newm_lines copy = { NULL, lines.n };
    if(lines.n){
        copy.at = allocate(lines.n, sizeof(int));
        memcpy(copy.at, lines.at, lines.n * sizeof(int));
    }
    return copy;
}

struct newm_state* newm_state_copy(const struct newm_state* state){
    struct newm_state* copy = allocate(1, sizeof(struct newm_state));
    *copy = *state;

    copy->workspaces = allocate(state->n_workspaces, sizeof(struct newm_ws_state));
    if(state->n_workspaces) memcpy(copy->workspaces, state->workspaces, state->n_workspaces * sizeof(struct newm_ws_state));
    for(size_t i=0; i<copy->n_workspaces; i++){
        copy->workspaces[i].rows = lines_copy(state->workspaces[i].rows);
        copy->workspaces[i].cols = lines_copy(state->workspaces[i].cols);
    }

    copy->views_capacity = state->n_views + 1;
    copy->views = allocate(copy->views_capacity, sizeof(struct newm_view_state));
    if(state->n_views) memcpy(copy->views, state->views, state->n_views * sizeof(struct newm_view_state));

    copy->index = allocate(state->index_size, sizeof(uint32_t));
    if(state->index_size) memcpy(copy->index, state->index, state->index_size * sizeof(uint32_t));
    return copy;
}

void newm_state_free(struct newm_state* state){
    if(!state) return;
    for(size_t i=0; i<state->n_workspaces; i++){
        free(state->workspaces[i].rows.at);
        free(state->workspaces[i].cols.at);
    }
    free(state->workspaces);
    free(state->views);
    free(state->index);
    free(state);
}

static bool lines_equal(struct newm_lines a, struct newm_lines b){
    return a.n == b.n && (!a.n || !memcmp(a.at, b.at, a.n * sizeof(int)));
}

static bool workspace_equal(const struct newm_ws_state* a, const struct newm_ws_state* b){
    return a->handle == b->handle && a->i == b->i && a->j == b->j && a->size == b->size && a->size_origin == b->size_origin &&
        lines_equal(a->rows, b->rows) && lines_equal(a->cols, b->cols) &&
        a->pinned == b->pinned && a->pinned_right == b->pinned_right && a->pinned_floats == b->pinned_floats && a->pinned_w == b->pinned_w &&
        a->lost_cols == b->lost_cols && a->lost_rows == b->lost_rows && a->loose == b->loose &&
        a->fullscreen == b->fullscreen && !memcmp(&a->before_fullscreen, &b->before_fullscreen, sizeof(a->before_fullscreen)) &&
        a->overview == b->overview && !memcmp(&a->before_overview, &b->before_overview, sizeof(a->before_overview)) &&
        a->top_bar_dy == b->top_bar_dy && a->bottom_bar_dy == b->bottom_bar_dy &&
        a->top_excluded == b->top_excluded && a->bottom_excluded == b->bottom_excluded;
}

static bool view_equal(const struct newm_view_state* a, const struct newm_view_state* b){
#define EQUAL(type, name) && a->name == b->name
    return true NEWM_VIEW_STATE(EQUAL);
#undef EQUAL
}

bool newm_state_equal(const struct newm_state* a, const struct newm_state* b){
    if(a->launcher_perc != b->launcher_perc || a->lock_perc != b->lock_perc || a->background_opacity != b->background_opacity ||
            a->final != b->final || a->n_workspaces != b->n_workspaces || a->n_views != b->n_views) return false;
    for(size_t i=0; i<a->n_workspaces; i++) if(!workspace_equal(&a->workspaces[i], &b->workspaces[i])) return false;
    for(size_t i=0; i<a->n_views; i++) if(!view_equal(&a->views[i], &b->views[i])) return false;
    return true;
}

/*
 * Workspaces and views
 */
struct newm_ws_state* newm_state_workspace(const struct newm_state* state, int ws){
    for(size_t i=0; i<state->n_workspaces; i++) if(state->workspaces[i].handle == ws) return &state->workspaces[i];
    return NULL;
}

struct newm_ws_state* newm_state_add_workspace(struct newm_state* state, int ws){
    state->workspaces = realloc(state->workspaces, (state->n_workspaces + 1) * sizeof(struct newm_ws_state));
    if(!state->workspaces) abort();
    struct newm_ws_state* added = &state->workspaces[state->n_workspaces++];
    memset(added, 0, sizeof(*added));
    added->handle = ws;
    added->i = added->j = -.5;
    added->size = NEWM_WS_SIZE;
    return added;
}

void newm_state_remove_workspace(struct newm_state* state, int ws){
    struct newm_ws_state* removed = newm_state_workspace(state, ws);
    if(!removed || state->n_workspaces == 1) return;
    newm_state_unpin(state, ws);

    int first = state->workspaces[removed == state->workspaces].handle;
    struct newm_extent there = newm_state_extent(state, first), moved = newm_state_extent(state, ws);
    bool is_empty = true;
    for(size_t i=0; i<state->n_views && is_empty; i++) is_empty = state->views[i].ws != first || !state->views[i].is_tiled;
    double di = is_empty ? 0. : floor(there.max_i) + 1. - floor(moved.min_i);
    double dj = is_empty ? 0. : floor(there.min_j) - floor(moved.min_j);

    free(removed->rows.at);
    free(removed->cols.at);
    size_t position = removed - state->workspaces;
    state->n_workspaces--;
    memmove(removed, removed + 1, (state->n_workspaces - position) * sizeof(struct newm_ws_state));

    for(size_t i=0; i<state->n_views; i++){
        struct newm_view_state* s = &state->views[i];
        if(s->ws != ws) continue;
        s->ws = first;
        s->i += di;
        s->j += dj;
        if(s->hidden) continue;
        s->float_i += di;
        s->float_j += dj;
    }
    newm_state_settle(state, first);
}

struct newm_view_state* newm_state_set_view(struct newm_state* state, const struct newm_view_state* view){
    struct newm_view_state* existing = newm_state_view(state, view->id);
    if(existing && existing->ws == view->ws){
        *existing = *view;
        return existing;
    }
    if(existing) newm_state_remove_view(state, view->id);

    if(state->n_views == state->views_capacity){
        state->views_capacity = 2 * state->views_capacity + 4;
        state->views = realloc(state->views, state->views_capacity * sizeof(struct newm_view_state));
        if(!state->views) abort();
    }
    state->views[state->n_views++] = *view;
    if(2 * (state->n_views + 1) > state->index_size) index_rebuild(state);
    else index_insert(state, state->n_views - 1);
    return &state->views[state->n_views - 1];
}

/* The one from before the overview: It is not going to return */
static void forget_fullscreen(struct newm_ws_state* ws){
    ws->before_overview.fullscreen = 0;
    ws->size_origin = ws->before_overview.size;
}

void newm_state_remove_view(struct newm_state* state, uint64_t id){
    struct newm_view_state* view = newm_state_view(state, id);
    if(!view) return;
    struct newm_ws_state* ws = newm_state_workspace(state, view->ws);
    if(ws && ws->pinned == id) ws->pinned = 0;
    if(ws && ws->before_fullscreen.view == id) ws->before_fullscreen.view = 0;
    if(ws && ws->before_overview.fullscreen == id) forget_fullscreen(ws);
    size_t position = view - state->views;
    state->n_views--;
    memmove(view, view + 1, (state->n_views - position) * sizeof(struct newm_view_state));
    index_rebuild(state);
}

void newm_state_move_view(struct newm_state* state, uint64_t id, int ws){
    struct newm_view_state* view = newm_state_view(state, id);
    if(!view || view->ws == ws) return;
    struct newm_view_state moved = *view;
    moved.ws = ws;
    newm_state_set_view(state, &moved);
}

void newm_state_unswallow(struct newm_state* state, uint64_t by){
    for(size_t i=0; i<state->n_views; i++) if(state->views[i].swallowed == by) state->views[i].swallowed = 0;
}

/*
 * Information
 */
struct newm_extent newm_state_extent(const struct newm_state* state, int ws){
    const struct newm_ws_state* ws_state = newm_state_workspace(state, ws);
    struct newm_extent extent = { INFINITY, INFINITY, -INFINITY, -INFINITY };

    for(size_t n=0; n<state->n_views; n++){
        const struct newm_view_state* s = &state->views[n];
        if(s->ws != ws || s->swallowed || s->hidden || s->id == ws_state->pinned || (s->moving && s->move_ws != ws)) continue;

        double i, j, w, h;
        if(s->is_tiled){
            i = s->i; j = s->j; w = s->w; h = s->h;
        }else if(!s->is_layer){
            i = s->float_i;
            j = s->float_j;
            w = s->float_w * ws_state->size / ws_state->width;
            h = s->float_h * ws_state->size / ws_state->height;
        }else{
            continue;
        }

        extent.min_i = min(extent.min_i, i);
        extent.min_j = min(extent.min_j, j);
        extent.max_i = max(extent.max_i, i + w - 1.);
        extent.max_j = max(extent.max_j, j + h - 1.);
    }
    return isinf(extent.min_i) ? (struct newm_extent){ 0 } : extent;
}

struct newm_columns newm_state_columns(const struct newm_ws_state* ws, double size){
    if(!ws->pinned || ws->fullscreen) return (struct newm_columns){ .free = size, .total = size };
    /* Windows keep their aspect ratio in an overview */
    double base = ws->overview ? ws->before_overview.size : size;
    double total = ws->pinned_w + max(1., base - ceil(ws->pinned_w));
    total = max(ws->pinned_w + 1., total * size / base);
    return (struct newm_columns){
        .left = ws->pinned_right ? 0. : ws->pinned_w, .right = ws->pinned_right ? ws->pinned_w : 0.,
        .free = total - ws->pinned_w, .total = total
    };
}

double newm_state_size_for(const struct newm_ws_state* ws, double w){
    bool narrower = ws->pinned && !ws->fullscreen && w > 1.;
    return narrower ? w + ceil(ws->pinned_w) : w;
}

bool newm_state_is_tile_free(const struct newm_state* state, int ws, int i, int j){
    for(size_t n=0; n<state->n_views; n++){
        const struct newm_view_state* s = &state->views[n];
        if(s->ws != ws || !s->is_tiled || s->swallowed) continue;
        if(floor(s->i) <= i && i <= ceil(s->i + s->w - 1.) && floor(s->j) <= j && j <= ceil(s->j + s->h - 1.)) return false;
    }
    return true;
}

bool newm_state_all_in_overview(const struct newm_state* state){
    for(size_t i=0; i<state->n_workspaces; i++) if(!state->workspaces[i].overview) return false;
    return true;
}

/* Without a move or resize in progress */
static void settled(const struct newm_view_state* s, double* i, double* j, double* w, double* h){
    *i = s->moving ? s->move_i : s->i;
    *j = s->moving ? s->move_j : s->j;
    *w = s->scaling ? s->scale_w : s->w;
    *h = s->scaling ? s->scale_h : s->h;
}

/*
 * Tiles in use
 */
int* newm_tiles_sum(const bool* used, int width, int height){
    int* sums = allocate(((size_t)width + 1) * (height + 1), sizeof(int));
    for(int y=0; y<height; y++){
        const int* above = &sums[y * (width + 1)];
        int* row = &sums[(y + 1) * (width + 1)], line = 0;
        for(int x=0; x<width; x++){
            line += used[y * width + x];
            row[x + 1] = above[x + 1] + line;
        }
    }
    return sums;
}

bool newm_tiles_free(const int* sums, int width, int height, int x, int y, int w, int h){
    int x1 = min(x + w, width), y1 = min(y + h, height);
    const int* top = &sums[y * (width + 1)], *bottom = &sums[y1 * (width + 1)];
    return bottom[x1] - bottom[x] - top[x1] + top[x] == 0;
}

/*
 * Rows and columns
 */
struct range {
    int from, to; // Excluding to
    int before; // Lines in all ranges before this one
};

/* Number of lines in the ranges (sorted, disjoint) which are <= at */
static int count_lines(const struct range* ranges, size_t n, double at){
    size_t lower = 0, upper = n;
    while(lower < upper){
        size_t middle = (lower + upper) / 2;
        if(ranges[middle].from <= at) lower = middle + 1;
        else upper = middle;
    }
    if(lower == 0) return 0;
    const struct range* last = &ranges[lower - 1];
    int within = floor(at) >= last->to ? last->to - last->from : (int)floor(at) - last->from + 1;
    return last->before + within;
}

static void remove_from(double* position, double* extent, const struct range* ranges, size_t n){
    int before = count_lines(ranges, n, *position);
    int within = count_lines(ranges, n, *position + *extent - 1.) - before;
    if(within > 0) *extent = max(1., *extent - within);
    *position -= before;
}

static int compare_ranges(const void* a, const void* b){
    const struct range* x = a, *y = b;
    return (x->from > y->from) - (x->from < y->from);
}

static size_t number_ranges(struct range* ranges, size_t n){
    int before = 0;
    for(size_t i=0; i<n; i++){
        ranges[i].before = before;
        before += ranges[i].to - ranges[i].from;
    }
    return n;
}

/* Turns what is used into the empty ranges in between */
static size_t find_gaps(struct range* used, size_t n){
    if(!n) return 0;
    qsort(used, n, sizeof(struct range), compare_ranges);
    size_t n_gaps = 0;
    int end = used[0].to;
    for(size_t i=1; i<n; i++){
        struct range next = used[i];
        if(next.from > end) used[n_gaps++] = (struct range){ end, next.from, 0 };
        if(next.to > end) end = next.to;
    }
    return number_ranges(used, n_gaps);
}

/* The place of the pinned window counts as empty: Remember which of its lines are removed */
static void remove_from_place(double* position, double extent, uint32_t* lost, const struct range* ranges, size_t n){
    int at = rint(*position), before = count_lines(ranges, n, at - 1.), up_to = before;
    for(int line=0; line<min(extent, 32.); line++){
        if(*lost & UINT32_C(1) << line) continue;
        int including = count_lines(ranges, n, at++);
        if(including > up_to) *lost |= UINT32_C(1) << line;
        up_to = including;
    }
    *position -= before;
}

/* Where something is once the lost lines are back */
static double with_lost(double position, double place, uint32_t lost){
    for(int line=0; lost; line++, lost >>= 1) if(lost & 1 && position >= place + line) position += 1.;
    return position;
}

/* Of a viewpoint, in between it stays at what comes afterwards */
static void remove_before(double* position, const struct range* ranges, size_t n){
    *position -= count_lines(ranges, n, *position - 1.);
}

static void remove_empty_lines(struct newm_state* state, struct newm_ws_state* ws){
    struct range* cols = allocate(2 * state->n_views, sizeof(struct range));
    struct range* rows = cols + state->n_views;
    size_t n = 0;
    for(size_t v=0; v<state->n_views; v++){
        const struct newm_view_state* s = &state->views[v];
        if(s->ws != ws->handle || !s->is_tiled) continue;
        double i, j, w, h;
        settled(s, &i, &j, &w, &h);
        int col = rint(i), row = rint(j);
        /* Rounded to nothing: Uses no line. The first one has to stay in place, as nothing before is removed */
        cols[n] = (struct range){ col, col + (int)rint(w), 0 };
        rows[n] = (struct range){ row, row + (int)rint(h), 0 };
        if(cols[n].to > cols[n].from && rows[n].to > rows[n].from) n++;
    }

    size_t n_cols = find_gaps(cols, n), n_rows = find_gaps(rows, n);
    if(n_cols || n_rows){
        for(size_t v=0; v<state->n_views; v++){
            struct newm_view_state* s = &state->views[v];
            if(s->ws != ws->handle) continue;
            if(s->id == ws->pinned){
                remove_from_place(&s->i, s->w, &ws->lost_cols, cols, n_cols);
                remove_from_place(&s->j, s->h, &ws->lost_rows, rows, n_rows);
                continue;
            }
            remove_from(&s->i, &s->w, cols, n_cols);
            remove_from(&s->j, &s->h, rows, n_rows);
        }
        remove_before(&ws->i, cols, n_cols);
        remove_before(&ws->j, rows, n_rows);
        if(ws->overview){
            remove_before(&ws->before_overview.i, cols, n_cols);
            remove_before(&ws->before_overview.j, rows, n_rows);
        }
        if(ws->fullscreen){
            remove_before(&ws->before_fullscreen.i, cols, n_cols);
            remove_before(&ws->before_fullscreen.j, rows, n_rows);
            remove_before(&ws->before_fullscreen.fs_i, cols, n_cols);
            remove_before(&ws->before_fullscreen.fs_j, rows, n_rows);
        }
    }
    free(cols);
}

void newm_state_constrain(struct newm_state* state, int ws){
    struct newm_ws_state* s = newm_state_workspace(state, ws);
    if(s->loose) return;
    remove_empty_lines(state, s);
    struct newm_extent extent = newm_state_extent(state, ws);
    double min_i = floor(extent.min_i), min_j = floor(extent.min_j), max_i = ceil(extent.max_i), max_j = ceil(extent.max_j);
    double i_size = max_i - min_i + 1., j_size = max_j - min_j + 1., cols = newm_state_columns(s, s->size).free;

    if(cols > i_size){
        s->i = min_i + .5 * i_size - .5 * cols;
    }else{
        s->i = min(max(s->i, min_i), max_i - cols + 1.);
    }
    if(s->size > j_size){
        s->j = min_j + .5 * j_size - .5 * s->size;
    }else{
        s->j = min(max(s->j, min_j), max_j - s->size + 1.);
    }
}

void newm_state_constrain_all(struct newm_state* state){
    for(size_t i=0; i<state->n_workspaces; i++) newm_state_constrain(state, state->workspaces[i].handle);
}

static void insert_lines(struct newm_state* state, struct newm_ws_state* ws, bool row, int at, int count){
    if(count <= 0) return;
    for(size_t v=0; v<state->n_views; v++){
        struct newm_view_state* s = &state->views[v];
        if(s->ws != ws->handle) continue;
        double* position = row ? &s->j : &s->i;
        double* extent = row ? &s->h : &s->w;
        if(*position >= at) *position += count;
        else if(s->id != ws->pinned && *position + *extent - 1. >= at) *extent += count;
    }
    struct newm_lines* lines = row ? &ws->rows : &ws->cols;
    lines->at = realloc(lines->at, (lines->n + count) * sizeof(int));
    if(!lines->at) abort();
    for(int n=0; n<count; n++) lines->at[lines->n++] = at + n;
}

static struct range* lines_to_ranges(struct newm_lines lines){
    struct range* ranges = allocate(lines.n, sizeof(struct range));
    for(size_t i=0; i<lines.n; i++) ranges[i] = (struct range){ lines.at[i], lines.at[i] + 1, 0 };
    qsort(ranges, lines.n, sizeof(struct range), compare_ranges);
    number_ranges(ranges, lines.n);
    return ranges;
}

/* What is visible stays it */
static void remove_intermediate(struct newm_state* state, struct newm_ws_state* ws){
    struct range* cols = lines_to_ranges(ws->cols);
    struct range* rows = lines_to_ranges(ws->rows);
    for(size_t v=0; v<state->n_views; v++){
        struct newm_view_state* s = &state->views[v];
        if(s->ws != ws->handle) continue;
        if(s->id == ws->pinned){
            s->i -= count_lines(cols, ws->cols.n, s->i - 1.);
            s->j -= count_lines(rows, ws->rows.n, s->j - 1.);
            continue;
        }
        remove_from(&s->i, &s->w, cols, ws->cols.n);
        remove_from(&s->j, &s->h, rows, ws->rows.n);
    }
    ws->i -= count_lines(cols, ws->cols.n, rint(ws->i));
    ws->j -= count_lines(rows, ws->rows.n, rint(ws->j));

    free(cols);
    free(rows);
    free(ws->cols.at);
    free(ws->rows.at);
    ws->cols = ws->rows = (struct newm_lines){ 0 };
}

/*
 * Stacks: Windows (at least partially) on the same tiles
 */
#define OVERLAP_BEFORE .2 // Tiles
#define OVERLAP_WITHIN .8

struct stacked {
    struct newm_view_state* view;
    double i, j, w, h;
    size_t parent;
};

static int compare_position(const void* a, const void* b){
    const struct stacked* x = a, *y = b;
    if(x->i != y->i) return x->i < y->i ? -1 : 1;
    return (x->view > y->view) - (x->view < y->view);
}

static size_t find_root(struct stacked* views, size_t at){
    while(views[at].parent != at){
        views[at].parent = views[views[at].parent].parent;
        at = views[at].parent;
    }
    return at;
}

static bool overlaps(double a, double a_extent, double b, double b_extent){
    return (b - OVERLAP_BEFORE <= a && a < b + b_extent - OVERLAP_WITHIN) || (a - OVERLAP_BEFORE <= b && b < a + a_extent - OVERLAP_WITHIN);
}

/* By stack, and within from bottom to top */
static int compare_stacked(const void* a, const void* b){
    const struct stacked* x = a, *y = b;
    if(x->parent != y->parent) return x->parent < y->parent ? -1 : 1;
    if(x->view->stack_idx != y->view->stack_idx) return x->view->stack_idx < y->view->stack_idx ? -1 : 1;
    return (x->view > y->view) - (x->view < y->view);
}

void newm_state_validate_stacks(struct newm_state* state, int ws, uint64_t moved){
    struct stacked* views = allocate(state->n_views, sizeof(struct stacked));
    size_t n = 0;
    for(size_t v=0; v<state->n_views; v++){
        struct newm_view_state* s = &state->views[v];
        if(s->ws != ws || !s->is_tiled || s->swallowed) continue;
        views[n].view = s;
        settled(s, &views[n].i, &views[n].j, &views[n].w, &views[n].h);
        n++;
    }

    /* From left to right, only those not ending before the next one starts have to be compared */
    qsort(views, n, sizeof(struct stacked), compare_position);
    for(size_t a=0; a<n; a++) views[a].parent = a;
    for(size_t a=0; a<n; a++){
        double end = views[a].i + max(views[a].w - OVERLAP_WITHIN, OVERLAP_BEFORE);
        for(size_t b=a+1; b<n && views[b].i <= end; b++){
            if(!overlaps(views[a].i, views[a].w, views[b].i, views[b].w) || !overlaps(views[a].j, views[a].h, views[b].j, views[b].h)) continue;
            size_t root_a = find_root(views, a), root_b = find_root(views, b);
            if(root_a < root_b) views[root_b].parent = root_a;
            else views[root_a].parent = root_b;
        }
    }
    for(size_t a=0; a<n; a++) views[a].parent = find_root(views, a);
    qsort(views, n, sizeof(struct stacked), compare_stacked);

    for(size_t start=0, end, id=0; start<n; start=end, id++){
        for(end=start+1; end<n && views[end].parent == views[start].parent; end++);

        for(size_t a=start; a+1<end; a++){
            if(views[a].view->id != moved) continue;
            struct stacked top = views[a];
            top.view->stack_idx = views[end - 1].view->stack_idx + 1;
            memmove(&views[a], &views[a + 1], (end - a - 1) * sizeof(struct stacked));
            views[end - 1] = top;
            break;
        }

        for(size_t a=start; a<end; a++){
            views[a].view->stack_id = id;
            views[a].view->stack_pos = a - start;
            views[a].view->stack_len = end - start;
        }
        if(end - start == 1) views[start].view->stack_idx = views[start].view->id;
    }
    free(views);
}

/*
 * Fullscreen, overview, viewpoint
 */
static void finish_fullscreen(struct newm_state* state, struct newm_ws_state* ws){
    const struct newm_view_state* pinned = ws->before_fullscreen.pinned ? newm_state_view(state, ws->before_fullscreen.pinned) : NULL;
    if(pinned && pinned->ws == ws->handle && pinned->is_tiled && !ws->pinned){
        newm_state_pin(state, pinned->id, ws->before_fullscreen.pinned_right);
        ws->pinned_w = ws->before_fullscreen.pinned_w;
        ws->pinned_floats = ws->before_fullscreen.pinned_floats;
    }
    memset(&ws->before_fullscreen, 0, sizeof(ws->before_fullscreen));
}

static void show_fullscreen(struct newm_ws_state* ws, uint64_t id, double i, double j){
    ws->before_fullscreen.view = id;
    ws->before_fullscreen.fs_i = ws->i = i;
    ws->before_fullscreen.fs_j = ws->j = j;
}

static bool fills_screen(const struct newm_ws_state* ws, double w, double h){
    double size = ws->before_fullscreen.fs_size;
    return ws->fullscreen && fabs(ws->size - size) + fabs(w - size) + fabs(h - size) < EPSILON;
}

static void validate_fullscreen(struct newm_state* state, struct newm_ws_state* ws){
    if(!ws->fullscreen) return;
    double moved = fabs(ws->i - ws->before_fullscreen.fs_i) + fabs(ws->j - ws->before_fullscreen.fs_j);
    if(moved + fabs(ws->size - ws->before_fullscreen.fs_size) <= EPSILON) return;

    /* Possibly there is another window which happens to be fullscreen */
    for(size_t v=0; v<state->n_views; v++){
        const struct newm_view_state* s = &state->views[v];
        if(s->ws != ws->handle || !s->is_tiled) continue;
        double i, j, w, h;
        settled(s, &i, &j, &w, &h);
        if(!fills_screen(ws, w, h) || fabs(i - ws->i) + fabs(j - ws->j) >= EPSILON) continue;
        show_fullscreen(ws, s->id, i, j);
        return;
    }
    newm_state_leave_fullscreen(state, ws->handle, true);
    newm_state_constrain(state, ws->handle);
}

void newm_state_validate_fullscreen(struct newm_state* state){
    if(conf.view_sticky_fullscreen) return;
    for(size_t i=0; i<state->n_workspaces; i++) validate_fullscreen(state, &state->workspaces[i]);
}

/* The viewpoint is still the one from before */
static void show_everything(struct newm_state* state, struct newm_ws_state* ws){
    struct newm_extent extent = newm_state_extent(state, ws->handle);
    struct newm_columns columns = newm_state_columns(ws, ws->size);
    double width = extent.max_i - extent.min_i + 1., height = extent.max_j - extent.min_j + 1.;
    double size = max((width + columns.left + columns.right + 2.) * ws->size / columns.total, height + 2.);
    ws->i = extent.min_i - (newm_state_columns(ws, size).free - width) / 2.;
    ws->j = extent.min_j - (size - height) / 2.;
    ws->size = size;
}

static bool may_be_fullscreen(const struct newm_ws_state* ws, const struct newm_view_state* view){
    return view && view->ws == ws->handle && (view->is_tiled || ws->pinned == view->id);
}

bool newm_state_suspend_overview(struct newm_state* state, int ws){
    struct newm_ws_state* s = newm_state_workspace(state, ws);
    if(!s->overview) return false;
    s->i = s->before_overview.i;
    s->j = s->before_overview.j;
    s->size = s->before_overview.size;
    s->overview = false;
    return true;
}

void newm_state_resume_overview(struct newm_state* state, int ws){
    struct newm_ws_state* s = newm_state_workspace(state, ws);
    s->before_overview.i = s->i;
    s->before_overview.j = s->j;
    s->before_overview.size = s->size;
    s->overview = true;
    uint64_t fullscreen = s->before_overview.fullscreen;
    if(fullscreen && !may_be_fullscreen(s, newm_state_view(state, fullscreen))) forget_fullscreen(s);
    show_everything(state, s);
}

void newm_state_set_overview(struct newm_state* state, int ws, bool overview, uint64_t focus){
    struct newm_ws_state* s = newm_state_workspace(state, ws);
    if(!s || s->overview == overview) return;

    if(overview){
        /* Only for now, and windows keep the size they have */
        double origin = s->size;
        uint64_t fullscreen = 0;
        if(s->fullscreen && !conf.view_sticky_fullscreen){
            fullscreen = s->before_fullscreen.view;
            newm_state_leave_fullscreen(state, ws, false);
            newm_state_constrain(state, ws);
        }
        s->before_overview.size_origin = s->size_origin;
        s->before_overview.top_bar_dy = s->top_bar_dy;
        s->before_overview.bottom_bar_dy = s->bottom_bar_dy;
        s->before_overview.fullscreen = fullscreen;
        s->size_origin = origin;
        s->top_bar_dy = s->bottom_bar_dy = 1.;
        newm_state_resume_overview(state, ws);
        return;
    }

    newm_state_suspend_overview(state, ws);
    uint64_t fullscreen = s->before_overview.fullscreen;
    s->size_origin = s->before_overview.size_origin;
    s->top_bar_dy = s->before_overview.top_bar_dy;
    s->bottom_bar_dy = s->before_overview.bottom_bar_dy;
    memset(&s->before_overview, 0, sizeof(s->before_overview));

    const struct newm_view_state* view = focus ? newm_state_view(state, focus) : NULL;
    if(!view) return;
    bool returns = fullscreen && may_be_fullscreen(s, newm_state_view(state, fullscreen));
    if(returns && (view->ws != ws || focus == fullscreen)) newm_state_enter_fullscreen(state, fullscreen);
    else if(view->ws == ws) newm_state_look_at(state, focus);
}

void newm_state_set_overview_all(struct newm_state* state, bool overview, uint64_t focus){
    for(size_t i=0; i<state->n_workspaces; i++) newm_state_set_overview(state, state->workspaces[i].handle, overview, focus);
}

static void look_at(struct newm_state* state, uint64_t id, bool zoom_out){
    const struct newm_view_state* view = newm_state_view(state, id);
    if(!view || view->is_layer || view->hidden) return;
    struct newm_ws_state* ws = newm_state_workspace(state, view->ws);
    if(ws->pinned == id){
        newm_state_leave_fullscreen(state, ws->handle, false); // Hides it
        return;
    }

    struct newm_columns columns = newm_state_columns(ws, ws->size);
    double ci = view->float_i + view->float_w * columns.total / ws->width / 2., cj = view->float_j + view->float_h * ws->size / ws->height / 2.;
    /* It does not have to be visible as a whole */
    if(!view->is_tiled && (ws->overview || (ws->i <= ci && ci <= ws->i + columns.free && ws->j <= cj && cj <= ws->j + ws->size))) return;

    if(!conf.view_sticky_fullscreen && ws->fullscreen){
        if(view->is_tiled && fills_screen(ws, view->w, view->h)){
            show_fullscreen(ws, id, view->i, view->j);
            return;
        }
        newm_state_leave_fullscreen(state, ws->handle, true);
    }

    double i = view->i, j = view->j, w = view->w, h = view->h;
    if(!view->is_tiled){
        i = floor(ci);
        j = floor(cj);
        w = h = 1.;
    }
    if(zoom_out){
        double whole = max(newm_state_size_for(ws, w), h);
        ws->size = max(ws->size, whole);
        if(ws->overview) ws->before_overview.size = max(ws->before_overview.size, whole);
    }
    /* Of what does not fit only a part is visible, without anything next to it */
    double end_i = i + w - newm_state_columns(ws, ws->size).free, end_j = j + h - ws->size;
    ws->i = max(min(ws->i, max(i, end_i)), min(i, end_i));
    ws->j = max(min(ws->j, max(j, end_j)), min(j, end_j));
}

void newm_state_focus(struct newm_state* state, uint64_t id){
    look_at(state, id, true);
}

void newm_state_look_at(struct newm_state* state, uint64_t id){
    look_at(state, id, false);
}

void newm_state_follow(struct newm_state* state, const struct newm_state* before, uint64_t id){
    const struct newm_view_state* from = newm_state_view(before, id), *to = newm_state_view(state, id);
    struct newm_ws_state* ws = newm_state_workspace(state, to->ws);
    if(ws->overview || from->ws != to->ws) return;
    if(from->w > newm_state_columns(ws, ws->size).free) ws->i += to->i - from->i;
    if(from->h > ws->size) ws->j += to->j - from->j;
}

void newm_state_settle(struct newm_state* state, int ws){
    bool overview = newm_state_suspend_overview(state, ws);
    newm_state_constrain(state, ws);
    if(overview) newm_state_resume_overview(state, ws);
}

/*
 * Pinned window
 */
void newm_state_pin(struct newm_state* state, uint64_t id, bool right){
    struct newm_view_state* view = newm_state_view(state, id);
    struct newm_ws_state* ws = newm_state_workspace(state, view->ws);
    if(ws->pinned == id){
        ws->pinned_right = right;
        return;
    }
    newm_state_unpin(state, ws->handle);
    view->is_tiled = false;
    view->stack_pos = 0;
    view->stack_len = 1;
    ws->pinned = id;
    ws->pinned_right = right;
    ws->pinned_floats = false;
    ws->pinned_w = view->w;
    ws->lost_cols = ws->lost_rows = 0;
    /* What is visible next to it stays where it is */
    if(!right) ws->i += ws->size - newm_state_columns(ws, ws->size).free;
}

static bool is_place_free(const struct newm_state* state, const struct newm_ws_state* ws, const struct newm_view_state* pinned){
    for(size_t v=0; v<state->n_views; v++){
        const struct newm_view_state* s = &state->views[v];
        if(s->ws != ws->handle || !s->is_tiled || s->swallowed) continue;
        double i = with_lost(s->i, pinned->i, ws->lost_cols), j = with_lost(s->j, pinned->j, ws->lost_rows);
        if(i < pinned->i + pinned->w && i + s->w > pinned->i && j < pinned->j + pinned->h && j + s->h > pinned->j) return false;
    }
    return true;
}

/* What is visible next to it moves to the left again */
static void close_gap(struct newm_ws_state* ws){
    if(!ws->pinned_right) ws->i -= ws->size - newm_state_columns(ws, ws->size).free;
}

static void return_to_place(struct newm_state* state, struct newm_ws_state* ws, const struct newm_view_state* pinned){
    for(size_t v=0; v<state->n_views; v++){
        struct newm_view_state* s = &state->views[v];
        if(s->ws != ws->handle || !s->is_tiled) continue;
        s->i = with_lost(s->i, pinned->i, ws->lost_cols);
        s->j = with_lost(s->j, pinned->j, ws->lost_rows);
    }
    ws->i = with_lost(ws->i, pinned->i, ws->lost_cols);
    ws->j = with_lost(ws->j, pinned->j, ws->lost_rows);
    close_gap(ws);
}

/* Where it is displayed, everything visible stays where it is */
static void place_next_to_visible(struct newm_state* state, struct newm_ws_state* ws, struct newm_view_state* pinned){
    double at = rint(ws->pinned_right ? ws->i + newm_state_columns(ws, ws->size).free : ws->i);

    /* Not in the middle of another window */
    for(bool moved = true; moved;){
        moved = false;
        for(size_t v=0; v<state->n_views; v++){
            const struct newm_view_state* other = &state->views[v];
            if(other->ws != ws->handle || !other->is_tiled || other->i >= at || other->i + other->w <= at) continue;
            at = other->i + other->w;
            moved = true;
        }
    }
    for(size_t v=0; v<state->n_views; v++){
        struct newm_view_state* other = &state->views[v];
        if(other->ws == ws->handle && other->is_tiled && other->i >= at) other->i += pinned->w;
    }

    if(!ws->pinned_right) ws->i = at;
    pinned->i = at;
    pinned->j = rint(ws->j);
    pinned->h = min(pinned->h, max(1., floor(ws->size)));
}

void newm_state_unpin(struct newm_state* state, int ws){
    struct newm_ws_state* s = newm_state_workspace(state, ws);
    struct newm_view_state* pinned = s->pinned ? newm_state_view(state, s->pinned) : NULL;
    if(!pinned) return;
    if(s->pinned_floats) close_gap(s);
    else if(is_place_free(state, s, pinned)) return_to_place(state, s, pinned);
    else place_next_to_visible(state, s, pinned);
    s->pinned = 0;
    pinned->is_tiled = !s->pinned_floats;
    s->pinned_floats = false;
}

void newm_state_enter_fullscreen(struct newm_state* state, uint64_t id){
    struct newm_view_state* view = newm_state_view(state, id);
    struct newm_ws_state* ws = newm_state_workspace(state, view->ws);
    ws->before_fullscreen.i = ws->i;
    ws->before_fullscreen.j = ws->j;
    ws->before_fullscreen.size = ws->size;
    if(ws->pinned == id){
        ws->before_fullscreen.pinned = id;
        ws->before_fullscreen.pinned_w = ws->pinned_w;
        ws->before_fullscreen.pinned_right = ws->pinned_right;
        ws->before_fullscreen.pinned_floats = ws->pinned_floats;
        ws->pinned_floats = false;
        newm_state_unpin(state, ws->handle);
    }

    int i = rint(view->i), j = rint(view->j), w = rint(view->w), h = rint(view->h);
    int size = w > h ? w : h;
    ws->fullscreen = true;
    ws->before_fullscreen.fs_size = ws->size = size;
    show_fullscreen(ws, id, i, j);

    insert_lines(state, ws, false, i + w, size - w);
    insert_lines(state, ws, true, j + h, size - h);
    view->w = view->h = size;
}

void newm_state_leave_fullscreen(struct newm_state* state, int ws, bool stay){
    struct newm_ws_state* s = newm_state_workspace(state, ws);
    if(!stay && s->before_overview.fullscreen) forget_fullscreen(s);
    if(!s->fullscreen) return;

    double i = s->before_fullscreen.i, j = s->before_fullscreen.j;
    bool returns = !stay && s->before_fullscreen.pinned && s->before_fullscreen.pinned == s->before_fullscreen.view;
    s->fullscreen = false;
    remove_intermediate(state, s);
    if(!stay){
        s->size = s->before_fullscreen.size;
        /* Unless it has been moved in the meantime */
        if(s->i >= i && s->i <= i + newm_state_columns(s, s->size).free - 1. && s->j >= j && s->j <= j + s->size - 1.){
            s->i = i;
            s->j = j;
        }
    }
    finish_fullscreen(state, s);
    if(!returns) return;
    /* That is about what is next to the pinned window, without the place it has had on the wall */
    newm_state_constrain(state, ws);
    s->i = i;
    s->j = j;
}
