#ifndef NEWM_STATE_H
#define NEWM_STATE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/*
 * Where everything is on the wall. Animations go from one state to the next, hence states are copied a lot: All windows are in
 * one array, together with an index by id.
 */
#define NEWM_VIEW_STATE(X) \
    X(uint64_t, id) /* wm_view::id */ \
    X(int, ws) /* newm_ws_state::handle */ \
    X(bool, is_tiled) \
    X(bool, is_layer) \
    X(bool, layer_initial) \
    X(uint64_t, swallowed) /* By this one, 0 if not */ \
    /* Tiled: Unit is tiles */ \
    X(double, i) X(double, j) X(double, w) X(double, h) \
    X(int, stack_id) X(int, stack_pos) X(int, stack_len) \
    X(int64_t, stack_idx) /* Comparable to a z-index, to restore the order */ \
    /* Being moved or resized: Where it came from */ \
    X(bool, moving) X(bool, scaling) \
    X(double, move_i) X(double, move_j) \
    X(int, move_ws) \
    X(double, scale_w) X(double, scale_h) \
    /* Floating: Position in tiles, size in pixels (0 to be hidden) */ \
    X(double, float_i) X(double, float_j) X(double, float_w) X(double, float_h) \
    X(bool, hidden) /* In the scratchpad: The position is relative to the size of the screen */

struct newm_view_state {
#define MEMBER(type, name) type name;
    NEWM_VIEW_STATE(MEMBER)
#undef MEMBER
};

struct newm_lines {
    int* at;
    size_t n;
};

#define NEWM_WS_SIZE 2. // Windows next to each other, unless zoomed
struct newm_ws_state {
    int handle;
    double width, height; // Of the workspace, pixels

    double i, j; // Top left tile, next to the pinned window
    double size; // Rows, and columns if nothing is pinned
    double size_origin; // Windows keep the size they have at this one, 0 if not set

    /* Empty rows and columns to make room for a fullscreen window which is not a square */
    struct newm_lines rows, cols;

    /* Always at the left or right edge. Neither tiled nor floating: Its position is the place on the wall it returns to */
    uint64_t pinned; // 0 for none
    bool pinned_right, pinned_floats; // Has been floating before
    double pinned_w;
    uint32_t lost_cols, lost_rows; // Lines of that place which have been removed as nothing else was there, one bit for each
    bool loose; // The viewpoint may be anywhere

    bool fullscreen;
    /* view is the one being fullscreen, 0 if it is gone. It has possibly been pinned, which is undone meanwhile. Compared as a whole, no padding */
    struct { double i, j, size, fs_i, fs_j, fs_size, pinned_w; uint64_t view, pinned; int pinned_right, pinned_floats; } before_fullscreen;
    bool overview;
    struct { double i, j, size, size_origin, top_bar_dy, bottom_bar_dy; uint64_t fullscreen; } before_overview; // Which one has been fullscreen

    double top_bar_dy, bottom_bar_dy;
    double top_excluded, bottom_excluded;
};

struct newm_viewpoint { double i, j, size; }; // Size is 0 for none

struct newm_state {
    double launcher_perc, lock_perc, background_opacity;
    bool final;

    struct newm_ws_state* workspaces;
    size_t n_workspaces;

    struct newm_view_state* views; // In the order they have been added to their workspace
    size_t n_views, views_capacity;
    uint32_t* index; // Open addressing: position in views + 1
    size_t index_size; // Power of two
};

struct newm_state* newm_state_new(void);
struct newm_state* newm_state_copy(const struct newm_state* state);
void newm_state_free(struct newm_state* state);
bool newm_state_equal(const struct newm_state* a, const struct newm_state* b);

struct newm_ws_state* newm_state_workspace(const struct newm_state* state, int ws);
struct newm_ws_state* newm_state_add_workspace(struct newm_state* state, int ws);
/* The windows of the removed one move on to the first one, to the right of what is there */
void newm_state_remove_workspace(struct newm_state* state, int ws);

/* Pointers are valid until views are added or removed */
struct newm_view_state* newm_state_view(const struct newm_state* state, uint64_t id);
struct newm_view_state* newm_state_set_view(struct newm_state* state, const struct newm_view_state* view);
void newm_state_remove_view(struct newm_state* state, uint64_t id);
void newm_state_move_view(struct newm_state* state, uint64_t id, int ws);
void newm_state_unswallow(struct newm_state* state, uint64_t by);

struct newm_extent { double min_i, min_j, max_i, max_j; };
struct newm_extent newm_state_extent(const struct newm_state* state, int ws);
/* Columns on the screen at this size: Of the pinned window, and what is left for the others - at least one. There is nothing pinned in fullscreen */
struct newm_columns { double left, right, free, total; };
struct newm_columns newm_state_columns(const struct newm_ws_state* ws, double size);
double newm_state_size_for(const struct newm_ws_state* ws, double w); // To have that many columns next to the pinned window
bool newm_state_is_tile_free(const struct newm_state* state, int ws, int i, int j);
/* Any part of a grid can be checked at once: Sums of what is above and to the left. To be freed by the caller */
int* newm_tiles_sum(const bool* used, int width, int height);
bool newm_tiles_free(const int* sums, int width, int height, int x, int y, int w, int h);
bool newm_state_all_in_overview(const struct newm_state* state);

/* All of them change state in place */
void newm_state_constrain(struct newm_state* state, int ws);
void newm_state_constrain_all(struct newm_state* state);
void newm_state_settle(struct newm_state* state, int ws); // Constrain, an overview shows everything afterwards
void newm_state_pin(struct newm_state* state, uint64_t id, bool right); // A tiled one
void newm_state_unpin(struct newm_state* state, int ws); // Back to its place, or next to what is visible if that is taken. Possibly floating
void newm_state_validate_stacks(struct newm_state* state, int ws, uint64_t moved);
void newm_state_validate_fullscreen(struct newm_state* state);
/*
 * focus: Possibly 0, view to look at afterwards. The zoom is that from before the overview, and what has been fullscreen is so again
 * unless another window has the focus now
 */
void newm_state_set_overview(struct newm_state* state, int ws, bool overview, uint64_t focus);
/*
 * In between it is as if there was no overview, for whatever needs or changes the viewpoint to return to. False if there is none, then
 * there is nothing to resume
 */
bool newm_state_suspend_overview(struct newm_state* state, int ws);
void newm_state_resume_overview(struct newm_state* state, int ws);
void newm_state_set_overview_all(struct newm_state* state, bool overview, uint64_t focus);
/* Move the viewpoint such that this one is visible, as a whole. In an overview also the one to return to */
void newm_state_focus(struct newm_state* state, uint64_t id);
/* The same without zooming out: Of a window larger than the screen only a part is visible */
void newm_state_look_at(struct newm_state* state, uint64_t id);
/* Wherever it has gone since then, of a window larger than the screen the same part remains visible */
void newm_state_follow(struct newm_state* state, const struct newm_state* before, uint64_t id);
void newm_state_enter_fullscreen(struct newm_state* state, uint64_t id); // Tiled or pinned
void newm_state_leave_fullscreen(struct newm_state* state, int ws, bool stay); // Also what an overview would return to, unless the viewpoint is to stay

#endif
