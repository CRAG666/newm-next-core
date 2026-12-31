#include <math.h>
#include <stdlib.h>
#include <string.h>

#include "layout.h"
#include "minmax.h"

static const char* const default_colors[] = { "#5cc8c0ff", "#ffb454ff", "#e8a0ffff", "#8fd16aff", "#f0716aff", "#7aa8ffff" };
#define N_DEFAULT_COLORS (sizeof(default_colors) / sizeof(default_colors[0]))

/*
 * Lifetime
 */
void newm_block_unref(struct newm_layout* layout, struct newm_block* block){
    if(!block || --block->refs) return;
    struct newm_block* newer;
    wl_list_for_each(newer, &layout->blocks, link){
        if(newer == block) break;
        newer->number--;
    }
    wl_list_remove(&block->link);
    free(block->color);
    free(block->name);
    free(block);
}

void newm_view_set_block(struct newm_view* view, struct newm_block* block){
    if(block) block->refs++;
    newm_block_unref(view->layout, view->block);
    view->block = block;
}

static size_t n_colors(void){
    return conf.blocks_colors ? newm_length(conf.blocks_colors) : N_DEFAULT_COLORS;
}

static const char* color_of(const struct newm_block* block){
    if(block->color) return block->color;
    size_t index = block->color_index % max(1, n_colors());
    return conf.blocks_colors ? newm_to_string(newm_at(conf.blocks_colors, index), "#ffffffff") : default_colors[index];
}

static struct newm_block* create_block(struct newm_layout* layout){
    struct newm_block* block = calloc(1, sizeof(struct newm_block));
    if(!block) abort();
    bool used = true;
    for(size_t i=0; i<n_colors() && used; i++){
        block->color_index = i;
        used = false;
        const struct newm_block* other;
        wl_list_for_each(other, &layout->blocks, link) used |= !strcmp(color_of(other), color_of(block));
    }
    if(used) block->color_index = layout->n_blocks_created;
    const struct newm_block* latest = wl_list_empty(&layout->blocks) ? NULL : wl_container_of(layout->blocks.next, latest, link);
    block->number = latest ? latest->number + 1 : 1;
    wl_list_insert(&layout->blocks, &block->link);
    layout->n_blocks_created++;
    return block;
}

/*
 * Information
 */
static struct newm_view* current_view(struct newm_layout* layout){
    struct newm_view* view;
    return wl_list_empty(&layout->focus_order) ? NULL : wl_container_of(layout->focus_order.next, view, focus_link);
}

double newm_blocks_far(const struct newm_ws_state* ws){
    /* Only what is visible counts: It is possible to zoom in from the overview, which is still called overview then */
    return min(1., max(0., ws->size - 2.));
}

bool newm_blocks_any(struct newm_layout* layout){
    const struct newm_view* view;
    wl_list_for_each(view, &layout->views, link) if(view->block) return true;
    return false;
}

bool newm_blocks_is_far(struct newm_layout* layout){
    if(!newm_blocks_any(layout)) return false;
    const struct newm_ws_state* ws = newm_state_workspace(layout->state, newm_layout_active_workspace(layout)->handle);
    return (ws->overview && newm_blocks_far(ws) >= 1.) || (ws->size >= conf.blocks_far && !ws->fullscreen);
}

double newm_score(double i1, double j1, double w1, double h1, int im, int jm, double i2, double j2, double w2, double h2){
    if(i1 == i2 && j1 == j2 && w1 == w2 && h1 == h2) return 1000.;
    if(im < 0){
        im = -im;
        i1 = -i1 - w1;
        i2 = -i2 - w2;
    }
    if(jm < 0){
        jm = -jm;
        j1 = -j1 - h1;
        j2 = -j2 - h2;
    }
    double d_i = i2 - i1 - w1, d_j = j2 - j1 - h1;
    if(im == 1 && jm == 1) return d_i < 0. || d_j < 0. ? 1000. : d_i + d_j;

    double ahead = jm == 1 ? d_j : d_i;
    double aside = jm == 1 ? max(i2 - i1 - w1, i1 - i2 - w2) : max(j2 - j1 - h1, j1 - j2 - h2);
    /* Side by side is better than corner to corner */
    return ahead < 0. ? 1000. : ahead + (aside >= 0. ? aside : -1.);
}

/*
 * Units
 */
static bool overlap(const struct newm_unit* a, const struct newm_unit* b){
    return a->x0 < b->x1 && b->x0 < a->x1 && a->y0 < b->y1 && b->y0 < a->y1;
}

static void include(struct newm_unit* unit, const struct newm_unit* other){
    unit->x0 = min(unit->x0, other->x0);
    unit->y0 = min(unit->y0, other->y0);
    unit->x1 = max(unit->x1, other->x1);
    unit->y1 = max(unit->y1, other->y1);
    unit->n += other->n;
}

static struct newm_unit unit_of(const struct newm_view_state* s){
    return (struct newm_unit){ .x0 = rint(s->i), .y0 = rint(s->j), .x1 = rint(s->i + s->w), .y1 = rint(s->j + s->h), .latest = s->id, .n = 1 };
}

struct part {
    struct newm_unit unit;
    size_t index; // Of the window
};

static int compare_parts(const void* a, const void* b){
    const struct part* x = a, *y = b;
    if(x->unit.x0 != y->unit.x0) return x->unit.x0 < y->unit.x0 ? -1 : 1;
    return (x->index > y->index) - (x->index < y->index);
}

/* Windows lying on top of each other. Getting larger, they possibly overlap even more */
static void merge_stacked(struct part* parts, size_t n, size_t* into){
    for(bool changed = n > 1; changed;){
        changed = false;
        qsort(parts, n, sizeof(struct part), compare_parts);
        for(size_t a=0; a<n; a++){
            for(size_t b=a+1; b<n && parts[b].unit.x0 < parts[a].unit.x1; b++){
                if(parts[b].unit.n == 0 || parts[a].unit.n == 0 || !overlap(&parts[a].unit, &parts[b].unit)) continue;
                include(&parts[a].unit, &parts[b].unit);
                parts[b].unit.n = 0;
                into[parts[b].index] = parts[a].index;
                changed = true;
            }
        }
        size_t left = 0;
        for(size_t a=0; a<n; a++) if(parts[a].unit.n) parts[left++] = parts[a];
        n = left;
    }
}

struct newm_units newm_units_find(struct newm_layout* layout, const struct newm_state* state, int ws){
    size_t n = state->n_views;
    struct newm_units units = { .at = calloc(n + 1, sizeof(struct newm_unit)), .of_view = malloc((n + 1) * sizeof(size_t)) };
    struct part* parts = calloc(n + 1, sizeof(struct part));
    size_t* into = malloc((n + 1) * sizeof(size_t));
    if(!units.at || !units.of_view || !parts || !into) abort();

    struct newm_block* block;
    wl_list_for_each(block, &layout->blocks, link) block->mark = SIZE_MAX;

    size_t n_parts = 0;
    for(size_t v=0; v<n; v++){
        const struct newm_view_state* s = &state->views[v];
        units.of_view[v] = SIZE_MAX;
        into[v] = v;
        if(s->ws != ws || !s->is_tiled || s->swallowed) continue;
        const struct newm_view* view = newm_view_find(layout, s->id);
        struct newm_unit unit = unit_of(s);
        if(!view || !view->block){
            parts[n_parts++] = (struct part){ .unit = unit, .index = v };
            continue;
        }
        if(view->block->mark == SIZE_MAX){
            view->block->mark = units.n;
            unit.block = view->block;
            units.at[units.n++] = unit;
        }else{
            include(&units.at[view->block->mark], &unit);
        }
        units.of_view[v] = view->block->mark;
    }

    merge_stacked(parts, n_parts, into);
    for(size_t v=0; v<n; v++){
        const struct newm_view_state* s = &state->views[v];
        if(s->ws != ws || !s->is_tiled || s->swallowed || units.of_view[v] != SIZE_MAX) continue;
        size_t root = v;
        while(into[root] != root) root = into[root];
        struct newm_unit unit = unit_of(s);
        /* The first one of them does not have to be the root */
        if(units.of_view[root] == SIZE_MAX){
            units.of_view[root] = units.n;
            units.at[units.n++] = unit_of(&state->views[root]);
        }
        if(root != v){
            include(&units.at[units.of_view[root]], &unit);
            units.of_view[v] = units.of_view[root];
        }
    }

    for(size_t v=0; v<n; v++){
        if(units.of_view[v] == SIZE_MAX) continue;
        struct newm_unit* unit = &units.at[units.of_view[v]];
        const struct newm_view* view = newm_view_find(layout, state->views[v].id), *latest = newm_view_find(layout, unit->latest);
        if(view && (!latest || view->focused_at > latest->focused_at)) unit->latest = view->id;
    }
    free(parts);
    free(into);
    return units;
}

void newm_units_finish(struct newm_units* units){
    free(units->at);
    free(units->of_view);
    *units = (struct newm_units){ 0 };
}

struct newm_unit* newm_units_of(const struct newm_units* units, const struct newm_state* state, uint64_t id){
    const struct newm_view_state* s = newm_state_view(state, id);
    size_t index = s ? units->of_view[s - state->views] : SIZE_MAX;
    return index == SIZE_MAX ? NULL : &units->at[index];
}

struct newm_unit* newm_units_next(const struct newm_units* units, const struct newm_unit* from, int di, int dj){
    struct newm_unit* best = NULL;
    double best_score = 1000.;
    for(size_t u=0; u<units->n; u++){
        struct newm_unit* to = &units->at[u];
        if(to == from) continue;
        double score = newm_score(from->x0, from->y0, from->x1 - from->x0, from->y1 - from->y0, di, dj, to->x0, to->y0, to->x1 - to->x0, to->y1 - to->y0);
        if(score >= best_score) continue;
        best = to;
        best_score = score;
    }
    return best;
}

/*
 * Moving them around
 */
static void shift(struct newm_unit* unit, int di, int dj){
    unit->x0 += di;
    unit->x1 += di;
    unit->y0 += dj;
    unit->y1 += dj;
    unit->di += di;
    unit->dj += dj;
}

static void apply_shifts(struct newm_state* state, struct newm_units* units){
    for(size_t v=0; v<state->n_views; v++){
        if(units->of_view[v] == SIZE_MAX) continue;
        state->views[v].i += units->at[units->of_view[v]].di;
        state->views[v].j += units->at[units->of_view[v]].dj;
    }
    for(size_t u=0; u<units->n; u++) units->at[u].di = units->at[u].dj = 0;
}

static int compare_places(int ax, int ay, int bx, int by){
    return ax != bx ? (ax < bx ? -1 : 1) : (ay > by) - (ay < by);
}

static int compare_before(const struct newm_unit* a, const struct newm_unit* b){
    int places = compare_places(a->x0 - a->di, a->y0 - a->dj, b->x0 - b->di, b->y0 - b->dj);
    return places ? places : (a > b) - (a < b);
}

static int compare_units(const struct newm_unit* a, const struct newm_unit* b){
    int places = compare_places(a->x0, a->y0, b->x0, b->y0);
    return places ? places : compare_before(a, b);
}

/* Heap with the leftmost one at the top */
static void sift_down(struct newm_unit** heap, size_t n, size_t at){
    for(size_t child; (child = 2 * at + 1) < n; at = child){
        if(child + 1 < n && compare_units(heap[child + 1], heap[child]) < 0) child++;
        if(compare_units(heap[at], heap[child]) <= 0) return;
        struct newm_unit* above = heap[at];
        heap[at] = heap[child];
        heap[child] = above;
    }
}

static void sift_up(struct newm_unit** heap, size_t at, struct newm_unit* unit){
    for(; at > 0 && compare_units(unit, heap[(at - 1) / 2]) < 0; at = (at - 1) / 2) heap[at] = heap[(at - 1) / 2];
    heap[at] = unit;
}

/* First one reaching below y */
static size_t find_row(struct newm_unit* const* column, size_t n, int y){
    size_t lower = 0;
    while(lower < n){
        size_t middle = (lower + n) / 2;
        if(column[middle]->y1 <= y) lower = middle + 1;
        else n = middle;
    }
    return lower;
}

/*
 * Moves units out of each others way, first stays where it is. From left to right, and they are only ever pushed to the right or down:
 * Of those already placed only the last ones of each row can be in the way, in column from top to bottom. n units and k pushes take
 * O((n + k) log n), besides closing gaps in column
 */
void newm_units_separate(struct newm_units* units, struct newm_unit* first){
    struct newm_unit** heap = malloc((2 * units->n + 1) * sizeof(struct newm_unit*)), **column = heap + units->n;
    if(!heap) abort();
    size_t n = 0, n_column = 0;
    for(size_t u=0; u<units->n; u++) if(&units->at[u] != first) heap[n++] = &units->at[u];
    for(size_t at=n/2; at>0; at--) sift_down(heap, n, at - 1);

    while(n){
        struct newm_unit* unit = heap[0], *in_way = overlap(first, unit) ? first : NULL;
        size_t from = find_row(column, n_column, unit->y0), to = from;
        for(; to<n_column && column[to]->y0 < unit->y1 && !in_way; to++) if(overlap(column[to], unit)) in_way = column[to];
        if(!in_way){
            memmove(&column[from + 1], &column[to], (n_column - to) * sizeof(struct newm_unit*));
            column[from] = unit;
            n_column += from + 1 - to;
            heap[0] = heap[--n];
        }else if(in_way != first && compare_before(unit, in_way) < 0){
            /* Pushed onto one which has been further to the right, and still has to be */
            shift(in_way, unit->x1 - in_way->x0, 0);
            memmove(&column[to - 1], &column[to], (n_column - to) * sizeof(struct newm_unit*));
            n_column--;
            sift_up(heap, n++, in_way);
            continue;
        }else{
            int di = in_way->x1 - unit->x0, dj = in_way->y1 - unit->y0;
            /* The wall rather gets wider than higher */
            if(di <= dj + 1) shift(unit, di, 0);
            else shift(unit, 0, dj);
        }
        sift_down(heap, n, 0);
    }
    free(heap);
}

/* Free tiles in this direction in between, negative if it is not there */
static int distance_to(const struct newm_unit* a, const struct newm_unit* b, int di, int dj){
    if(di != 0 && a->y0 < b->y1 && b->y0 < a->y1) return di > 0 ? b->x0 - a->x1 : a->x0 - b->x1;
    if(dj != 0 && a->x0 < b->x1 && b->x0 < a->x1) return dj > 0 ? b->y0 - a->y1 : a->y0 - b->y1;
    return -1;
}

/*
 * Resized windows. Those which have already been stacked stay it
 */
struct tile {
    struct newm_view_state* view;
    struct newm_unit before, now;
    bool pulled;
};

static void push(struct tile* tiles, size_t n, const struct tile* by, int di, int dj){
    for(size_t t=0; t<n; t++){
        struct tile* tile = &tiles[t];
        if(tile == by || !overlap(&tile->now, &by->now) || overlap(&tile->before, &by->before)) continue;
        int within = -distance_to(&by->now, &tile->now, di, dj);
        shift(&tile->now, di * within, dj * within);
        push(tiles, n, tile, di, dj);
    }
}

static bool is_free(const struct tile* tiles, size_t n, const struct tile* tile, const struct newm_unit* place){
    for(size_t t=0; t<n; t++){
        if(&tiles[t] != tile && overlap(&tiles[t].now, place) && !overlap(&tiles[t].before, &tile->before)) return false;
    }
    return true;
}

/* Whatever has been next to it follows, unless there is something in its way */
static void pull(struct tile* tiles, size_t n, const struct tile* by, int di, int dj, int distance){
    for(size_t t=0; t<n; t++){
        struct tile* tile = &tiles[t];
        if(tile == by || tile->pulled || distance_to(&by->before, &tile->before, di, dj) != 0) continue;
        struct newm_unit place = tile->now;
        shift(&place, -di * distance, -dj * distance);
        if(!is_free(tiles, n, tile, &place)) continue;
        tile->now = place;
        tile->pulled = true;
        pull(tiles, n, tile, di, dj, distance);
    }
}

void newm_blocks_fit(struct newm_layout* layout, struct newm_state* state, const struct newm_view* view, const struct newm_view_state* before){
    struct tile* tiles = calloc(state->n_views, sizeof(struct tile));
    if(!tiles) abort();
    int ws = newm_state_view(state, view->id)->ws;
    struct tile* this = NULL;
    size_t n = 0;
    for(size_t v=0; v<state->n_views; v++){
        struct newm_view_state* s = &state->views[v];
        const struct newm_view* other = newm_view_find(layout, s->id);
        if(s->ws != ws || !s->is_tiled || s->swallowed || !other || other->block != view->block) continue;
        if(other == view) this = &tiles[n];
        tiles[n++] = (struct tile){ .view = s, .before = unit_of(other == view ? before : s), .now = unit_of(s) };
    }
    if(this){
        if(this->now.x1 > this->before.x1) push(tiles, n, this, 1, 0);
        if(this->now.x0 < this->before.x0) push(tiles, n, this, -1, 0);
        if(this->now.y1 > this->before.y1) push(tiles, n, this, 0, 1);
        if(this->now.y0 < this->before.y0) push(tiles, n, this, 0, -1);
        if(this->now.x1 < this->before.x1) pull(tiles, n, this, 1, 0, this->before.x1 - this->now.x1);
        for(size_t t=0; t<n; t++) tiles[t].pulled = false;
        if(this->now.y1 < this->before.y1) pull(tiles, n, this, 0, 1, this->before.y1 - this->now.y1);
    }
    for(size_t t=0; t<n; t++){
        tiles[t].view->i += tiles[t].now.di;
        tiles[t].view->j += tiles[t].now.dj;
    }
    free(tiles);
}

/* Changes places with the next one in this direction, or moves on by one tile if there is none */
static void move_unit(struct newm_units* units, struct newm_unit* unit, int di, int dj){
    struct newm_unit* other = NULL;
    int best = 0;
    for(size_t u=0; u<units->n; u++){
        int distance = &units->at[u] == unit ? -1 : distance_to(unit, &units->at[u], di, dj);
        if(distance < 0 || (other && distance >= best)) continue;
        other = &units->at[u];
        best = distance;
    }

    if(!other){
        shift(unit, di, dj);
    }else{
        struct newm_unit a = *unit, b = *other;
        if(di > 0){
            shift(unit, b.x1 - a.x1, 0);
            shift(other, a.x0 - b.x0, 0);
        }else if(di < 0){
            shift(unit, b.x0 - a.x0, 0);
            shift(other, a.x1 - b.x1, 0);
        }else if(dj > 0){
            shift(unit, 0, b.y1 - a.y1);
            shift(other, 0, a.y0 - b.y0);
        }else{
            shift(unit, 0, b.y0 - a.y0);
            shift(other, 0, a.y1 - b.y1);
        }
    }
    newm_units_separate(units, unit);
}

/* For another window in a block: A gap if there is one, otherwise the block grows and stays about as wide as high */
static void find_place(const struct newm_state* state, const struct newm_units* units, const struct newm_unit* unit, int w, int h, int* i, int* j){
    int width = unit->x1 - unit->x0, height = unit->y1 - unit->y0;
    bool* used = calloc((size_t)width * height + 1, sizeof(bool));
    if(!used) abort();
    for(size_t v=0; v<state->n_views; v++){
        if(units->of_view[v] != (size_t)(unit - units->at)) continue;
        struct newm_unit taken = unit_of(&state->views[v]);
        for(int y=taken.y0; y<taken.y1; y++) for(int x=taken.x0; x<taken.x1; x++) used[(y - unit->y0) * width + x - unit->x0] = true;
    }

    int* sums = newm_tiles_sum(used, width, height);
    free(used);

    double best = INFINITY;
    for(int x=0; x<=width; x++){
        for(int y=0; y<=height; y++){
            if((x == width && y == height) || !newm_tiles_free(sums, width, height, x, y, w, h)) continue;
            double nw = max(width, x + w), nh = max(height, y + h);
            double score = max(nw, nh) + .1 * nw * nh + .001 * y + .0001 * x;
            if(score >= best) continue;
            best = score;
            *i = unit->x0 + x;
            *j = unit->y0 + y;
        }
    }
    free(sums);
}

/*
 * Placement
 */
void newm_blocks_join(struct newm_view* view){
    if(view->block) return;
    struct newm_view* previous;
    wl_list_for_each(previous, &view->layout->focus_order, focus_link){
        if(previous == view) continue;
        if(newm_view_is_tiled(previous, view->layout->state)) newm_view_set_block(view, previous->block);
        return;
    }
}

bool newm_blocks_place(struct newm_view* view, const struct newm_state* state, int ws, int w, int h, int* i, int* j){
    if(!view->block) return false;
    struct newm_units units = newm_units_find(view->layout, state, ws);
    bool found = false;
    for(size_t u=0; u<units.n && !found; u++){
        if(units.at[u].block != view->block) continue;
        find_place(state, &units, &units.at[u], w, h, i, j);
        found = true;
    }
    newm_units_finish(&units);
    return found;
}

static struct newm_unit* find_block_below(struct newm_units* units, const struct newm_unit* unit){
    for(size_t u=0; u<units->n; u++) if(&units->at[u] != unit && units->at[u].block && overlap(&units->at[u], unit)) return &units->at[u];
    return NULL;
}

/* Its block stays where it is, but no window without a block gets into one */
void newm_blocks_make_room(struct newm_layout* layout, struct newm_state* state, struct newm_view* view){
    const struct newm_view_state* s = newm_state_view(state, view->id);
    if(!s || !newm_blocks_any(layout)) return;
    struct newm_units units = newm_units_find(layout, state, s->ws);
    struct newm_unit* this = newm_units_of(&units, state, view->id);
    if(this){
        struct newm_unit* below = this->block ? NULL : find_block_below(&units, this);
        newm_units_separate(&units, below ? below : this);
        apply_shifts(state, &units);
    }
    newm_units_finish(&units);
}

/* To be called with every new state, whatever might have led there */
void newm_blocks_validate(struct newm_layout* layout, struct newm_state* state){
    if(!newm_blocks_any(layout)) return;
    struct newm_view* current = current_view(layout);
    for(size_t w=0; w<state->n_workspaces; w++){
        const struct newm_ws_state* ws = &state->workspaces[w];
        if(ws->fullscreen) continue;
        struct newm_units units = newm_units_find(layout, state, ws->handle);
        struct newm_unit* this = current ? newm_units_of(&units, state, current->id) : NULL;
        const struct newm_unit* below = this && !this->block ? find_block_below(&units, this) : NULL;
        if(below){
            /* Dropped onto it, e.g. using the touchpad */
            newm_view_set_block(current, below->block);
            newm_units_finish(&units);
            units = newm_units_find(layout, state, ws->handle);
            this = newm_units_of(&units, state, current->id);
        }
        if(units.n > 1){
            newm_units_separate(&units, this ? this : &units.at[0]);
            apply_shifts(state, &units);
        }
        newm_units_finish(&units);
    }
}

/*
 * Actions
 */
static void make_way(struct newm_layout* layout, struct newm_state* state, const struct newm_view* view, int ws){
    struct newm_units units = newm_units_find(layout, state, ws);
    newm_units_separate(&units, newm_units_of(&units, state, view->id));
    apply_shifts(state, &units);
    newm_units_finish(&units);
}

/* Counting corners */
static bool is_next_to(const struct newm_units* units, const struct newm_state* state, const struct newm_unit* target, size_t unit, uint64_t except){
    struct newm_unit grown = { .x0 = target->x0 - 1, .y0 = target->y0 - 1, .x1 = target->x1 + 1, .y1 = target->y1 + 1 };
    for(size_t v=0; v<state->n_views; v++){
        if(units->of_view[v] != unit || state->views[v].id == except) continue;
        struct newm_unit member = unit_of(&state->views[v]);
        if(overlap(&grown, &member)) return true;
    }
    return false;
}

void newm_blocks_return(struct newm_layout* layout, const struct newm_state* state, struct newm_view* view){
    if(!view->block || !newm_view_is_tiled(view, state)) return;
    const struct newm_view_state* s = newm_state_view(state, view->id);
    struct newm_units units = newm_units_find(layout, state, s->ws);
    const struct newm_unit* this = newm_units_of(&units, state, view->id);
    struct newm_unit target = unit_of(s);
    if(this->n > 1 && !is_next_to(&units, state, &target, this - units.at, view->id)) newm_view_set_block(view, NULL);
    newm_units_finish(&units);
}

void newm_block_move_window(struct newm_layout* layout, struct newm_change* change, struct newm_state* state, struct newm_view* view){
    struct newm_view_state* s = newm_state_view(state, view->id);
    struct newm_units units = newm_units_find(layout, state, s->ws);
    struct newm_unit* this = newm_units_of(&units, state, view->id);
    if(!this){
        newm_units_finish(&units);
        return;
    }
    bool alone = this->block && this->n == 1;

    struct newm_view_state moved = *s;
    moved.i += change->i;
    moved.j += change->j;
    struct newm_unit target = unit_of(&moved);
    const struct newm_unit* other = NULL;
    for(size_t u=0; u<units.n && !other; u++) if(&units.at[u] != this && units.at[u].block && overlap(&units.at[u], &target)) other = &units.at[u];

    if(alone){
        move_unit(&units, this, change->i, change->j);
        apply_shifts(state, &units);
        newm_units_finish(&units);
        return;
    }
    if(other){
        /* Enter the block next to us, at the side we are coming from */
        newm_view_set_block(view, other->block);
        if(change->i != 0){
            s->i = change->i > 0 ? other->x0 - rint(s->w) : other->x1;
            s->j = min(max(target.y0, other->y0), other->y1 - 1);
        }else{
            s->i = min(max(target.x0, other->x0), other->x1 - 1);
            s->j = change->j > 0 ? other->y0 - rint(s->h) : other->y1;
        }
    }else{
        s->i = target.x0;
        s->j = target.y0;
        if(this->block){
            /* Otherwise it has been taken out */
            if(!is_next_to(&units, state, &target, this - units.at, view->id)) newm_view_set_block(view, NULL);
        }
    }
    newm_units_finish(&units);
    make_way(layout, state, view, s->ws);
}

void newm_block_move(struct newm_layout* layout, struct newm_change* change, struct newm_state* state, struct newm_view* view){
    struct newm_units units = newm_units_find(layout, state, newm_state_view(state, view->id)->ws);
    struct newm_unit* this = newm_units_of(&units, state, view->id);
    if(this){
        move_unit(&units, this, change->i, change->j);
        apply_shifts(state, &units);
    }
    newm_units_finish(&units);
}

/*
 * One block out of two units, the one of view and the one found next to it. Whatever is not in a block yet comes over to the other one
 */
void newm_block_merge(struct newm_layout* layout, struct newm_change* change, struct newm_state* state, struct newm_view* view){
    int ws = newm_state_view(state, view->id)->ws;
    struct newm_units units = newm_units_find(layout, state, ws);
    struct newm_unit* this = newm_units_of(&units, state, view->id);
    struct newm_unit* other = this ? newm_units_next(&units, this, change->i, change->j) : NULL;
    if(!other){
        newm_units_finish(&units);
        return;
    }

    bool comes_here = !other->block && this->block;
    struct newm_unit* a = comes_here ? this : other, *b = comes_here ? other : this;
    struct newm_block* block = a->block ? a->block : create_block(layout);
    if(b->block && b->block->name && !block->name) block->name = strdup(b->block->name);

    /* Right next to it, on the side where it has been. Side by side, on the same level */
    int di = b->x0 >= a->x1 ? a->x1 - b->x0 : b->x1 <= a->x0 ? a->x0 - b->x1 : 0;
    int dj = b->y0 >= a->y1 ? a->y1 - b->y0 : b->y1 <= a->y0 ? a->y0 - b->y1 : 0;
    bool beside = b->x0 >= a->x1 || b->x1 <= a->x0, above_or_below = b->y0 >= a->y1 || b->y1 <= a->y0;
    if(beside && above_or_below) dj = a->y0 - b->y0;
    shift(b, di, dj);
    apply_shifts(state, &units);

    block->refs++;
    size_t index_a = a - units.at, index_b = b - units.at;
    for(size_t v=0; v<state->n_views; v++){
        struct newm_view* member = units.of_view[v] == index_a || units.of_view[v] == index_b ? newm_view_find(layout, state->views[v].id) : NULL;
        if(member) newm_view_set_block(member, block);
    }
    newm_block_unref(layout, block);
    newm_units_finish(&units);
    make_way(layout, state, view, ws);
}

/* A new block for this window, next to the one it has been in. Dissolves a block consisting of nothing else */
void newm_block_group(struct newm_layout* layout, struct newm_change* change, struct newm_state* state, struct newm_view* view){
    struct newm_view_state* s = newm_state_view(state, view->id);
    struct newm_units units = newm_units_find(layout, state, s->ws);
    const struct newm_unit* this = newm_units_of(&units, state, view->id);
    if(this && this->block && this->n == 1){
        newm_view_set_block(view, NULL);
    }else if(this){
        if(this->block || this->n > 1){
            s->i = this->x1;
            s->j = this->y0;
        }
        newm_view_set_block(view, create_block(layout));
    }
    newm_units_finish(&units);
    if(view->block) make_way(layout, state, view, s->ws);
}

void newm_block_dissolve(struct newm_layout* layout, struct newm_change* change, struct newm_state* state, struct newm_view* view){
    const struct newm_block* block = view->block;
    if(!block) return;
    struct newm_view* member;
    wl_list_for_each(member, &layout->views, link) if(member->block == block) newm_view_set_block(member, NULL);
}

/*
 * Display
 */
static bool find_extent(struct newm_layout* layout, const struct newm_state* state, int ws, const struct newm_block* block, struct newm_unit* extent){
    extent->n = 0;
    for(size_t v=0; v<state->n_views; v++){
        const struct newm_view_state* s = &state->views[v];
        if(s->ws != ws || !s->is_tiled || s->swallowed) continue;
        const struct newm_view* view = newm_view_find(layout, s->id);
        if(!view || view->block != block) continue;
        struct newm_unit unit = unit_of(s);
        if(extent->n) include(extent, &unit);
        else *extent = unit;
    }
    return extent->n;
}

struct appearance {
    double z_index, nearby;
    bool only_in_overview, dimmed;
};

/* Area of the block on the screen, false if there is none */
static bool reduce_block(struct newm_widget* widget, const struct newm_state* state, struct newm_down* down, const struct appearance* appearance){
    struct newm_layout* layout = widget->layout;
    const struct newm_workspace* ws = newm_layout_workspace(layout, widget->ws);
    const struct newm_ws_state* s = newm_state_workspace(state, widget->ws);
    struct newm_unit extent;
    down->opacity = 0.;
    if(!ws || !s || !find_extent(layout, state, widget->ws, widget->block.block, &extent)) return false;

    struct newm_columns columns = newm_state_columns(s, s->size);
    double fx = ws->width / columns.total, fy = (ws->height - s->top_excluded - s->bottom_excluded) / s->size;
    double far = newm_blocks_far(s), gap = max(1., .5 * conf.blocks_gap * far);
    down->box = (struct newm_box){
        ws->x + (columns.left + extent.x0 - s->i) * fx + gap, ws->y + s->top_excluded + (extent.y0 - s->j) * fy + gap,
        (extent.x1 - extent.x0) * fx - 2. * gap, (extent.y1 - extent.y0) * fy - 2. * gap
    };
    down->z_index = appearance->z_index;
    if(s->fullscreen || (appearance->only_in_overview && !s->overview)) down->opacity = 0.;
    else down->opacity = appearance->nearby + (1. - appearance->nearby) * far;

    const struct newm_view* current = current_view(layout);
    if(appearance->dimmed && !(current && current->block == widget->block.block)) down->opacity *= min(1., max(0., conf.blocks_inactive));
    down->opacity *= state->background_opacity;
    down->has_workspace = true;
    down->workspace = newm_tiles_area(ws, s);
    return true;
}

static bool reduce_frame(struct newm_widget* widget, const struct newm_state* state, struct newm_down* down){
    reduce_block(widget, state, down, &(struct appearance){ .z_index = 400., .nearby = min(1., max(0., conf.blocks_nearby)), .dimmed = true });
    return true;
}

/* Behind the windows and their shadows. Its edge is hidden by the frame */
static bool reduce_fill(struct newm_widget* widget, const struct newm_state* state, struct newm_down* down){
    if(!reduce_block(widget, state, down, &(struct appearance){ .z_index = -500., .only_in_overview = true, .dimmed = true })) return true;
    down->box = (struct newm_box){ down->box.x + 1., down->box.y + 1., down->box.w - 2., down->box.h - 2. };
    return true;
}

/* Would be on top of the windows when nearby */
static bool reduce_label(struct newm_widget* widget, const struct newm_state* state, struct newm_down* down){
    if(!reduce_block(widget, state, down, &(struct appearance){ .z_index = 401. })) return true;
    double w = widget->block.width, h = widget->block.height;
    double align = !strcmp(conf.blocks_label, "left") ? 0. : !strcmp(conf.blocks_label, "right") ? 1. : .5;
    down->box = (struct newm_box){ down->box.x + conf.blocks_radius + (down->box.w - 2. * conf.blocks_radius - w) * align, down->box.y - h / 2., w, h };
    return true;
}

static void finish_widget(struct newm_widget* widget){
    newm_block_unref(widget->layout, widget->block.block);
}

static struct newm_widget* create_widget(struct newm_layout* layout, int ws, struct newm_block* block, bool (*reduce)(struct newm_widget*, const struct newm_state*, struct newm_down*)){
    struct newm_widget* widget = newm_widget_create(layout, -1, false, &layout->block_widgets, reduce);
    widget->ws = ws;
    widget->finish = finish_widget;
    widget->block.block = block;
    block->refs++;
    return widget;
}

static void create_widgets(struct newm_layout* layout, const struct newm_workspace* ws, struct newm_block* block){
    double scale = newm_layout_scale(layout, ws);
    struct newm_color c = newm_color(NULL, color_of(block));
    if(conf.blocks_width > 0.){
        newm_widget_primitive(create_widget(layout, ws->handle, block, reduce_frame), "rounded_corners_border", 0, NULL, 11,
                (float[]){ c.r, c.g, c.b, c.a, c.r, c.g, c.b, c.a, 0., conf.blocks_radius * scale, conf.blocks_width * scale });
    }
    if(conf.blocks_fill > 0.){
        float tint = conf.blocks_tint;
        newm_widget_primitive(create_widget(layout, ws->handle, block, reduce_fill), "rounded_corners_rect", 0, NULL, 5,
                (float[]){ c.r * tint, c.g * tint, c.b * tint, conf.blocks_fill, max(0., conf.blocks_radius - 1.) * scale });
    }
    if(block->name && *block->name){
        struct newm_widget* label = create_widget(layout, ws->handle, block, reduce_label);
        newm_widget_label(label, block->name, conf.blocks_font, conf.blocks_font_size, INFINITY, c, NULL, scale, &label->block.width, &label->block.height);
    }
}

static void validate_widgets(struct newm_layout* layout){
    struct newm_unit extent;
    struct newm_widget* widget, *tmp;
    wl_list_for_each_safe(widget, tmp, &layout->block_widgets, group_link){
        if(!newm_layout_workspace(layout, widget->ws) || !find_extent(layout, layout->state, widget->ws, widget->block.block, &extent)) newm_widget_destroy(widget);
    }

    for(size_t w=0; w<layout->n_workspaces; w++){
        const struct newm_workspace* ws = &layout->workspaces[w];
        struct newm_block* block;
        wl_list_for_each(block, &layout->blocks, link){
            bool exists = false;
            wl_list_for_each(widget, &layout->block_widgets, group_link) exists |= widget->ws == ws->handle && widget->block.block == block;
            if(!exists && find_extent(layout, layout->state, ws->handle, block, &extent)) create_widgets(layout, ws, block);
        }
    }
}

void newm_blocks_update(struct newm_layout* layout){
    newm_widgets_destroy(&layout->block_widgets);
    validate_widgets(layout);
}

void newm_blocks_animate(struct newm_layout* layout, const struct newm_state* from, const struct newm_state* to, double duration){
    validate_widgets(layout);
    struct newm_widget* widget;
    wl_list_for_each(widget, &layout->block_widgets, group_link){
        struct newm_down current = newm_down_default, next = newm_down_default;
        widget->reduce(widget, from, &current);
        widget->reduce(widget, to, &next);
        bool stays = next.box.w != 0.;
        /* Fade in or out at the only place we know */
        if(current.box.w == 0.) current.box = next.box;
        if(!stays) next.box = current.box;
        if(!widget->anim.has_displayed) current.opacity = 0.;

        /* Labels do not get any smaller */
        double w = widget->block.width / 2., h = widget->block.height / 2.;
        struct newm_interpolation interpolation = newm_interpolate_widget(layout, -1, &current, &next, &(struct newm_box){ w, h, w, h }, true);
        interpolation.show_in_camera = stays && widget->reduce != reduce_fill ? to->background_opacity : 0.;
        newm_anim_start(layout, &widget->anim, &interpolation, duration);
    }
}
