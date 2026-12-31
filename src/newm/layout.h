#ifndef NEWM_LAYOUT_H
#define NEWM_LAYOUT_H

#include <stdint.h>
#include <sys/types.h>
#include <wayland-server.h>

#include "wm/wm_config.h"

#include "anim.h"
#include "config.h"
#include "gesture.h"
#include "keys.h"
#include "state.h"

struct wm_content;
struct wm_layout;
struct wm_widget;
struct wm_composite;
struct wm_view;
struct newm_overlay;
struct newm_jump;
struct lh_table;
struct newm_ipc;
struct newm_bus;
struct newm_auth;
struct newm_view;
struct newm_widget;

struct newm_output {
    char* name;
    char* description;
    int key;
    double scale;
    int x, y, width, height; // Logical pixels
};

/* The outputs overlapping each other */
struct newm_workspace {
    int handle;
    int x, y, width, height;
    bool prevent_anim;
    uint64_t focus_hint; // Window to focus when switching to this workspace
    uint64_t focus_before_layer;
    struct newm_camera camera; // Only while animations are being created
};

/*
 * Blocks: Parts of the wall made of several windows, which are moved as a whole. They are solid, that is no other window ever
 * gets in between, and the others make room for them.
 */
struct newm_block {
    size_t refs;
    struct wl_list link; // newm_layout::blocks
    size_t color_index; // In the configuration, which may change
    char* color; // Instead of it, possibly NULL
    char* name; // Possibly NULL
    size_t mark; // Used by newm_units_find
    size_t number; // Counted from the oldest one
};

/* What is moved as a whole: Either a block, or a window (several if they are stacked) not belonging to any */
struct newm_unit {
    struct newm_block* block;
    int x0, y0, x1, y1;
    int di, dj; // To be moved
    uint64_t latest; // The window used last
    size_t n;
};

struct newm_units {
    struct newm_unit* at;
    size_t n;
    size_t* of_view; // By position in newm_state::views, SIZE_MAX if in none
};

/* Names of windows, each of them stands for a single one */
struct newm_mark {
    struct wl_list link; // newm_view::marks
    struct newm_view* view;
    char name[];
};

struct newm_up {
    bool mapped, floating, focused, fullscreen, maximized, resizing, shows_csd;
    int constraints[10];
    int n_constraints;
    int offset_x, offset_y, width, height;
    int fixed_output;
};

/* Named like their part of the configuration */
#define NEWM_PANELS(X) X(LOCK, lock) X(LAUNCHER, launcher) X(TOP_BAR, top_bar) X(BOTTOM_BAR, bottom_bar) X(BAR, bar)
#define NEWM_PANEL_ENUM(constant, name) NEWM_PANEL_##constant,
enum newm_panel { NEWM_PANELS(NEWM_PANEL_ENUM) NEWM_N_PANELS, NEWM_PANEL_NONE = -1 };
#undef NEWM_PANEL_ENUM
enum newm_kind { NEWM_KIND_PANEL, NEWM_KIND_LAYER, NEWM_KIND_FLOATING, NEWM_KIND_TILED };

struct newm_view {
    struct wl_list link; // newm_layout::views
    struct wl_list focus_link; // newm_layout::focus_order
    struct newm_layout* layout;
    struct wm_view* wm_view;
    uint64_t id;
    uint64_t focused_at; // Counter, 0 if never
    uint64_t opened_from; // The window which had the focus, 0 for none
    struct newm_viewpoint opened_at; // What has been visible, as seen from that window: Until this one is closed the wall possibly changes
    struct newm_view* parent;
    enum newm_panel panel;
    struct newm_block* block;

    struct newm_up up;
    bool has_up;
    struct newm_down down;
    bool has_down;
    bool damaged;

    /* See view.rules */
    struct {
        int floating; // -1 if not given
        bool has_size, has_pos;
        double w, h, x, y;
        double opacity;
        bool shadow;
        int blur_radius, blur_passes; // 0 for none
    } rules;

    bool mapped; // Is part of the state
    bool waiting_for_show;
    double created;
    enum newm_kind initial_kind;
    struct newm_down initial;
    bool has_initial;

    struct newm_anim anim;
    int anim_geometry[4]; // See validate_animation in view.c

    /* To be done with the next update, -1 for nothing */
    int pending_fullscreen;
    bool pending_close, pending_size, told_fullscreen;
    bool wants_fullscreen; // From the beginning
    bool opened_fullscreen; // Because of that, which ends with it

    struct wl_list marks; // newm_mark::link
    struct wl_list scratchpad_link; // newm_layout::scratchpad, on its own if it is not in there

    struct newm_widget* shadow, *blur;
    struct wl_list ssds; // newm_widget::group_link
};

struct newm_widget {
    struct wl_list link; // newm_layout::widgets
    struct wl_list group_link; // Of whoever created it
    struct newm_layout* layout;
    struct wm_content* content;
    struct wm_widget* widget; // Either this one
    struct wm_composite* composite; // .. or this one
    int output; // Key, -1 for all

    /* What is displayed according to state, if there is no animation. Returns false to leave it as it is */
    bool (*reduce)(struct newm_widget* widget, const struct newm_state* state, struct newm_down* down);
    /* Possibly NULL, after an animation or reduce. For everything changing all the time */
    void (*post)(struct newm_widget* widget, struct newm_down* down);
    void (*finish)(struct newm_widget* widget); // Possibly NULL, before it is destroyed
    bool damaged;
    struct newm_anim anim;

    struct newm_view* view;
    int ws;
    union {
        struct { bool left, top; } corner;
        struct { double radius; bool lit; double light_x, light_y; bool has_box; struct newm_box box; } border;
        struct { struct newm_block* block; double width, height; } block;
        struct { size_t index; double width, height; bool shown; } label;
        struct { uint64_t id; int order; double width, height; bool still; struct newm_box box; double opacity, last, appeared; bool started; } background; // Size of the image
        struct { bool bottom; char* texts; } bar;
    };
};

/* Something going to happen to the state, one after the other */
struct newm_change {
    struct wl_list link; // newm_layout::changes
    /*
     * Creates the state in the beginning (possibly left at NULL) and in the end of the animation out of layout->state. If the
     * latter is NULL nothing happens
     */
    void (*reduce)(struct newm_layout* layout, struct newm_change* change, struct newm_state** initial, struct newm_state** final);
    void (*then)(struct newm_layout* layout);
    double duration;
    bool overlay_safe; // May happen while there is an overlay
    bool always; // Even if the state itself does not change

    /* Whatever reduce needs */
    uint64_t view, other;
    int i, j, ws;
    bool flag;
    struct newm_viewpoint viewpoint;
    struct newm_state* state; // Owned
    struct newm_value* windows; // Owned
    void (*change_blocks)(struct newm_layout* layout, struct newm_change* change, struct newm_state* state, struct newm_view* view);

    struct newm_state* final;
    double started; // 0 if not yet
    struct newm_overlay* overlay; // In this case it is not an animation at all
};

struct newm_layout {
    const struct newm_frontend* frontend;
    const char* config_path;
    struct wm_config core_config;
    bool debug;
    bool ready;
    bool was_locked, was_fullscreen;
    struct wl_event_loop* loop;

    double now; // Of the current frame, seconds
    struct newm_state* state;
    double lock_perc; // As displayed
    struct newm_anim lock_anim;
    bool lock_damaged;
    double lock_restarted;
    bool sleeping; // Waiting for the lock

    struct newm_output* outputs;
    size_t n_outputs;
    struct newm_workspace* workspaces;
    size_t n_workspaces;
    int active_workspace; // The one the cursor is on
    int focused_workspace; // Overrides the former, -1 for none

    struct wl_list views; // newm_view::link
    struct newm_view** views_by_id; // Open addressing
    size_t views_size, n_views;
    struct wl_list focus_order; // newm_view::focus_link, most recent first
    uint64_t focus_counter;
    uint64_t pending_focus; // View which gets it with its next update, 0 for none
    uint64_t last_window;

    struct wl_list widgets; // newm_widget::link
    struct wl_list borders; // newm_widget::group_link
    struct wl_list block_widgets; // newm_widget::group_link
    struct wl_list static_widgets; // newm_widget::group_link
    struct wl_list labels; // newm_widget::group_link, see jump.c
    struct wl_list wallpapers; // wallpaper::link
    struct wl_list backgrounds; // newm_widget::group_link, the latest is the first

    struct wl_list blocks; // newm_block::link
    size_t n_blocks_created;
    struct lh_table* marks; // newm_mark by name, NULL until there is one
    struct wl_list scratchpad; // newm_view::scratchpad_link: first those which are shown, then the one to be shown next

    /* Focus border */
    struct {
        uint64_t view;
        struct newm_down box; // logical_box is what matters
        bool hidden;
        bool skip_animate;
        double turned, turn_started; // Negative if not turning
        double loop_angle, looped;
        double light_updated;
        bool light_pending;
    } focus;

    /* Animations and overlays */
    struct wl_list changes; // newm_change::link
    struct newm_change* change; // In progress
    struct newm_overlay* overlay;
    bool constant_damage;
    bool workspaces_changed; // Tell newmctl
    bool start_from_display;
    struct wl_event_source* tick_timer;
    double tick_at; // Of the timer
    bool views_waiting; // For the size they have been asked for

    /* Input */
    struct newm_keys keys;
    uint32_t modifiers;
    double cursor_x, cursor_y;
    struct newm_gestures gestures;

    /* Idle */
    double last_activity;
    int idle_level;
    bool idle_inhibited;
    struct wl_event_source* idle_timer;

    struct wl_event_source* bar_timer;
    struct wl_event_source* start_timer; // What has to wait a bit after the start
    bool faded_in;

    struct newm_ipc* ipc;
    struct newm_bus* bus;
    struct newm_auth* auth;
    char* last_workspaces;
};

extern struct newm_layout* newm;

double newm_now(void);
/* Runs in a shell, detached */
void newm_spawn(const char* command);

/*
 * layout.c
 */
void newm_layout_init(struct newm_layout* layout);
void newm_layout_finish(struct newm_layout* layout);
void newm_layout_change(struct newm_layout* layout, struct wm_layout* outputs);
void newm_layout_ready(struct newm_layout* layout);
bool newm_layout_load_config(struct newm_layout* layout, bool fallback, char** error);
void newm_layout_setup(struct newm_layout* layout, bool reconfigure);

struct newm_output* newm_layout_output(struct newm_layout* layout, int key);
struct newm_workspace* newm_layout_workspace(struct newm_layout* layout, int handle);
struct newm_workspace* newm_layout_workspace_at(struct newm_layout* layout, double x, double y);
struct newm_workspace* newm_layout_active_workspace(struct newm_layout* layout);
void newm_layout_update_active_workspace(struct newm_layout* layout);

void newm_layout_damage(struct newm_layout* layout);
void newm_layout_request_frame(void);
/* Takes over state */
void newm_layout_set_state(struct newm_layout* layout, struct newm_state* state);
bool newm_layout_is_locked(struct newm_layout* layout);
void newm_layout_update(struct newm_layout* layout);
void newm_layout_tick(struct newm_layout* layout);
void newm_layout_schedule_tick(struct newm_layout* layout, double seconds);
struct newm_state* newm_layout_target(struct newm_layout* layout); // Where the animation in progress leads to
void newm_layout_validate(struct newm_layout* layout, struct newm_state* state);

/* The result is owned by the layout, its arguments may be set until the next iteration of the event loop */
struct newm_change* newm_animate(struct newm_layout* layout, double duration,
        void (*reduce)(struct newm_layout*, struct newm_change*, struct newm_state**, struct newm_state**));
/* To this state, which is taken over. Part of an overlay */
struct newm_change* newm_animate_to(struct newm_layout* layout, struct newm_state* state, double duration, void (*then)(struct newm_layout*));

bool newm_layout_lock(struct newm_layout* layout, bool anim, bool dim); // False if there is nothing to unlock with
void newm_layout_session_lock(struct newm_layout* layout, bool locked);
void newm_layout_run(struct newm_value* action); // A command or a function of the configuration
void newm_layout_unlock(struct newm_layout* layout);
void newm_layout_terminate(struct newm_layout* layout);
void newm_layout_toggle_fullscreen(struct newm_layout* layout, int fullscreen);
double newm_layout_scale(struct newm_layout* layout, const struct newm_workspace* ws); // Of its first output
void newm_layout_focus_view(struct newm_layout* layout, struct newm_view* view); // Shows all of it
void newm_layout_go_to(struct newm_layout* layout, struct newm_view* view); // Keeps the zoom
void newm_layout_show(struct newm_view* view, struct newm_state* state, bool whole); // Either of them, within a change
void newm_layout_activity(struct newm_layout* layout);
void newm_layout_inhibit_idle(struct newm_layout* layout, bool inhibit);
void newm_layout_restart_idle(struct newm_layout* layout); // What inhibits it has changed
/* Opened by the launcher, which is closed */
void newm_layout_launch(struct newm_layout* layout, const char* command);
bool newm_layout_update_config(struct newm_layout* layout, char** error);
/* On top of the configuration in use, until it is loaded again */
void newm_layout_set_options(struct newm_layout* layout, struct newm_value* options);

/* Input, returns whether clients should not get it */
bool newm_layout_key(struct newm_layout* layout, bool pressed, const char* keysym);
void newm_layout_modifiers(struct newm_layout* layout, uint32_t depressed);
bool newm_layout_motion(struct newm_layout* layout, double dx, double dy, double x, double y);
bool newm_layout_button(struct newm_layout* layout);
bool newm_layout_axis(struct newm_layout* layout, bool horizontal, double delta);
void newm_layout_sleep(struct newm_layout* layout, bool sleep);

struct json_object* newm_layout_describe(struct newm_layout* layout);
struct json_object* newm_layout_describe_workspaces(struct newm_layout* layout);
bool newm_layout_command(struct newm_layout* layout, const char* command, const char* argument, char** message);
bool newm_action_takes_name(const char* name); // As the first argument
bool newm_layout_run_action(const char* name, size_t n_words, const char* const* words, char** message);

/*
 * view.c
 */
struct newm_view* newm_view_find(struct newm_layout* layout, uint64_t id);
struct newm_view* newm_view_focused(struct newm_layout* layout);
struct newm_view* newm_view_find_focus(struct newm_layout* layout); // The one which is about to be focused, if there is any
void newm_view_create(struct newm_layout* layout, struct wm_view* wm_view);
void newm_view_destroy(struct newm_view* view);
void newm_view_event(struct newm_view* view, const char* event);
void newm_view_update(struct newm_view* view);
void newm_view_reconfigure(struct newm_view* view);
void newm_view_reduce(struct newm_view* view, const struct newm_state* state, struct newm_down* down);
void newm_view_animate(struct newm_view* view, const struct newm_state* from, const struct newm_state* to, double duration);
void newm_view_focus(struct newm_view* view);
bool newm_view_is_tiled(const struct newm_view* view, const struct newm_state* state);
bool newm_view_is_float(const struct newm_view* view, const struct newm_state* state);
bool newm_view_is_pinned(const struct newm_view* view, const struct newm_state* state);
bool newm_view_is_layer(const struct newm_view* view);
bool newm_view_needs_ssd(const struct newm_view* view);
const char* newm_view_title(const struct newm_view* view);
const char* newm_view_app_id(const struct newm_view* view);
pid_t newm_view_pid(const struct newm_view* view);
struct newm_value* newm_view_describe(const struct newm_view* view); // For the configuration
/* before: Coming from another workspace, NULL if it is new. Only for a new one an overview ends */
void newm_view_show_tiled(struct newm_view* view, struct newm_workspace* ws, const struct newm_state* state, const struct newm_view_state* before,
        struct newm_state** initial, struct newm_state** final);
struct newm_box newm_tiles_area(const struct newm_workspace* ws, const struct newm_ws_state* ws_state); // Without the pinned window
void newm_view_toggle_floating(struct newm_view* view, struct newm_state* state);
void newm_view_note_workspace(struct newm_view* view, const struct newm_view_state* s); // The one in use is where this one is
struct newm_view* newm_view_find_swallower(struct newm_view* view);
struct newm_view* newm_view_used_before(const struct newm_view* view, const struct newm_state* state, int ws); // Of this workspace, NULL if there is none
/* Which workspace a window belongs to when being moved. Position (and size, if tiled) are changed accordingly */
struct newm_workspace* newm_view_closest_workspace(struct newm_view* view, struct newm_workspace* ws, double* i, double* j, double* w, double* h);
void newm_view_damage_decorations(struct newm_view* view);

/*
 * widget.c
 */
/* width and height to whole pixels, or whole logical ones, around the center */
struct newm_box newm_round(struct newm_layout* layout, struct newm_box box, bool logical);
struct newm_box newm_snap(struct newm_box box);
struct newm_widget* newm_widget_create(struct newm_layout* layout, int output, bool composite, struct wl_list* group,
        bool (*reduce)(struct newm_widget*, const struct newm_state*, struct newm_down*));
void newm_widget_destroy(struct newm_widget* widget);
void newm_widgets_destroy(struct wl_list* group);
void newm_widget_update(struct newm_widget* widget);
void newm_widget_primitive(struct newm_widget* widget, const char* name, size_t n_ints, const int* ints, size_t n_floats, const float* floats);
/* cairo_surface_t */
struct _cairo_surface;
void newm_widget_surface(struct newm_widget* widget, struct _cairo_surface* surface);
/* Text on a colored background, radius is at most half of its height. Without text_color it is a readable one. Returns its size in logical pixels */
void newm_widget_label(struct newm_widget* widget, const char* text, const char* font, double font_size, double radius, struct newm_color color,
        const struct newm_color* text_color, double scale, double* width, double* height);
void newm_widget_animate(struct newm_widget* widget, const struct newm_state* from, const struct newm_state* to, double duration, const struct newm_box* margins);

void newm_backgrounds_setup(struct newm_layout* layout); // Whatever is configured differently now, as soon as it is loaded
bool newm_backgrounds_tick(struct newm_layout* layout); // Returns whether one of them is still appearing
void newm_backgrounds_animate(struct newm_layout* layout, const struct newm_state* from, const struct newm_state* to, double duration);
void newm_backgrounds_destroy(struct newm_layout* layout);
void newm_widgets_setup(struct newm_layout* layout); // Everything which depends on nothing but outputs and configuration
void newm_widgets_animate(struct newm_layout* layout, const struct newm_state* from, const struct newm_state* to, double duration);
void newm_view_validate_decorations(struct newm_view* view, int floating); // -1 to look at the state
void newm_view_destroy_decorations(struct newm_view* view);

/*
 * focus.c
 */
void newm_focus_setup(struct newm_layout* layout);
void newm_focus_damage(struct newm_layout* layout);
/* from, to: Possibly NULL, if this happens together with an animation */
void newm_focus_update(struct newm_layout* layout, struct newm_view* view, const struct newm_state* to);
void newm_focus_clear(struct newm_layout* layout);
void newm_focus_animate(struct newm_layout* layout, const struct newm_state* from, const struct newm_state* to, double duration);
void newm_focus_motion(struct newm_layout* layout);
#define NEWM_TICK (1. / 30.)
bool newm_focus_loops(struct newm_layout* layout); // Whether the gradient is turning
double newm_focus_tick(struct newm_layout* layout); // Seconds until it has to be called again, 0 if it does not

/*
 * blocks.c
 */
struct newm_units newm_units_find(struct newm_layout* layout, const struct newm_state* state, int ws);
void newm_units_finish(struct newm_units* units);
void newm_units_separate(struct newm_units* units, struct newm_unit* first); // Such that they do not overlap, first stays where it is
struct newm_unit* newm_units_of(const struct newm_units* units, const struct newm_state* state, uint64_t view);
double newm_blocks_far(const struct newm_ws_state* ws); // From 0 (nearby, it is about windows) to 1 (it is about blocks)
bool newm_blocks_any(struct newm_layout* layout);
bool newm_blocks_is_far(struct newm_layout* layout);
void newm_view_set_block(struct newm_view* view, struct newm_block* block);
void newm_block_unref(struct newm_layout* layout, struct newm_block* block);
void newm_blocks_join(struct newm_view* view); // New windows belong to the block they have been opened in
bool newm_blocks_place(struct newm_view* view, const struct newm_state* state, int ws, int w, int h, int* i, int* j);
/* Others of the same block, or without one, get out of the way of a resized window, and follow it when it got smaller */
void newm_blocks_fit(struct newm_layout* layout, struct newm_state* state, const struct newm_view* view, const struct newm_view_state* before);
void newm_blocks_make_room(struct newm_layout* layout, struct newm_state* state, struct newm_view* view);
void newm_blocks_validate(struct newm_layout* layout, struct newm_state* state);
void newm_blocks_return(struct newm_layout* layout, const struct newm_state* state, struct newm_view* view); // To the wall: It leaves its block unless it is next to it
/* Next unit in this direction, or NULL */
struct newm_unit* newm_units_next(const struct newm_units* units, const struct newm_unit* from, int di, int dj);
void newm_block_move_window(struct newm_layout* layout, struct newm_change* change, struct newm_state* state, struct newm_view* view);
void newm_block_move(struct newm_layout* layout, struct newm_change* change, struct newm_state* state, struct newm_view* view);
void newm_block_merge(struct newm_layout* layout, struct newm_change* change, struct newm_state* state, struct newm_view* view);
void newm_block_group(struct newm_layout* layout, struct newm_change* change, struct newm_state* state, struct newm_view* view);
void newm_block_dissolve(struct newm_layout* layout, struct newm_change* change, struct newm_state* state, struct newm_view* view);

/* Frames and names, created anew after outputs, the configuration, or a name have changed */
void newm_blocks_update(struct newm_layout* layout);
void newm_blocks_animate(struct newm_layout* layout, const struct newm_state* from, const struct newm_state* to, double duration);

double newm_score(double i1, double j1, double w1, double h1, int im, int jm, double i2, double j2, double w2, double h2);

/*
 * marks.c
 */
struct newm_view* newm_marks_find(struct newm_layout* layout, const char* name);
void newm_marks_add(struct newm_view* view, const char* name); // Takes it away from the one which had it
bool newm_marks_remove(struct newm_layout* layout, const char* name);
void newm_marks_clear(struct newm_view* view);

/*
 * scratchpad.c - windows out of sight until they are needed
 */
bool newm_scratchpad_contains(const struct newm_view* view);
void newm_scratchpad_move(struct newm_view* view);
void newm_scratchpad_toggle(struct newm_layout* layout, struct newm_view* view); // NULL for the focused one, or the next one
/* Change state in place */
void newm_scratchpad_show(struct newm_view* view, struct newm_state* state);
void newm_scratchpad_leave(struct newm_view* view, struct newm_state* state);

/*
 * jump.c - choose a window by typing its label
 */
struct newm_jump* newm_jump_create(const uint64_t* views, size_t n, bool everything); // Not only what is visible anyway
void newm_jump_free(struct newm_jump* jump);
void newm_jump_start(struct newm_layout* layout, struct newm_jump* jump);
/* Both return whether it is over */
bool newm_jump_key(struct newm_layout* layout, struct newm_jump* jump, const char* keysym);
bool newm_jump_button(struct newm_layout* layout, struct newm_jump* jump);
void newm_jump_forget_view(struct newm_layout* layout, uint64_t id); // Its label
void newm_jump_finish(struct newm_layout* layout, struct newm_jump* jump);
void newm_jump_animate(struct newm_layout* layout, const struct newm_state* from, const struct newm_state* to, double duration);

/*
 * overlay.c
 */
struct newm_gesture;
struct newm_overlay* newm_overlay_launcher(struct newm_layout* layout);
struct newm_overlay* newm_overlay_jump(struct newm_layout* layout, struct newm_jump* jump); // Takes it over
struct newm_overlay* newm_overlay_move_floating(struct newm_layout* layout, struct newm_view* view);
bool newm_overlay_enter(struct newm_layout* layout, struct newm_overlay* overlay); // Takes it over, false if there is one already
void newm_overlay_start(struct newm_layout* layout, struct newm_overlay* overlay);
void newm_overlay_exit(struct newm_layout* layout);
void newm_overlay_free(struct newm_overlay* overlay);
void newm_overlay_frame(struct newm_layout* layout);
void newm_overlay_forget_view(struct newm_layout* layout, uint64_t id);
bool newm_overlay_is_launcher(const struct newm_overlay* overlay);
bool newm_overlay_ready(struct newm_layout* layout);
bool newm_overlay_waits(const struct newm_overlay* overlay); // For input, nothing changes until then
bool newm_overlay_key(struct newm_layout* layout, bool pressed, const char* keysym);
bool newm_overlay_modifiers(struct newm_layout* layout, uint32_t modifiers, uint32_t last);
void newm_overlay_motion(struct newm_layout* layout, double dx, double dy);
bool newm_overlay_button(struct newm_layout* layout);
/* A new gesture, returns whether it is captured */
bool newm_overlay_gesture(struct newm_layout* layout, struct newm_gesture* gesture);

/*
 * panels.c
 */
void newm_panels_start(struct newm_layout* layout);
void newm_panels_reconfigure(void); // Start those not running, restart those with another command
bool newm_panels_request(const char* name, const char* command); // Whatever is configured, without a command that of newm
void newm_panels_stop(void);
enum newm_panel newm_panels_find(pid_t pid);
bool newm_panels_available(enum newm_panel panel); // There is a program, and it could be started

/*
 * auth.c
 */
struct newm_auth* newm_auth_create(struct newm_layout* layout);
void newm_auth_destroy(struct newm_auth* auth);
bool newm_auth_is_greeter(const struct newm_auth* auth);
void newm_auth_init_session(struct newm_auth* auth);
void newm_auth_lock(struct newm_auth* auth);
/* The request pending, NULL if there is none. id changes with every new one */
struct json_object* newm_auth_request(const struct newm_auth* auth, int* id);
void newm_auth_reply(struct newm_auth* auth, int id, struct json_object* reply);
void newm_auth_done(struct newm_auth* auth);
/* Whether agents may use the desktop, until newm ends. The outcome is the event agents: on or refused. False if it is not possible now */
bool newm_auth_allow_agents(struct newm_auth* auth, const char* password);
void newm_auth_refuse_agents(struct newm_auth* auth);
bool newm_auth_allows_agents(const struct newm_auth* auth);

/*
 * ipc.c - socket used by desktop shells, NEWM_SOCKET
 */
struct newm_ipc* newm_ipc_create(struct newm_layout* layout);
void newm_ipc_destroy(struct newm_ipc* ipc);
bool newm_ipc_emit(struct newm_ipc* ipc, const char* name, struct json_object* argument); // Takes over argument
void newm_ipc_auth(struct newm_ipc* ipc); // The request has changed
void newm_ipc_changed(struct newm_ipc* ipc); // Possibly the state has

/*
 * script.c - events, timers and programs of the configuration
 */
/* What is added in between belongs to the new configuration, and replaces that of the one before if successful */
void newm_script_load(void);
void newm_script_loaded(struct newm_layout* layout, bool success);
void newm_script_start(struct newm_layout* layout); // Timers, as soon as there is an event loop
/* Both return the id for newm_script_cancel */
struct newm_value* newm_script_on(struct newm_layout* layout, const char* event, struct newm_value* function);
struct newm_value* newm_script_after(struct newm_layout* layout, double seconds, bool repeats, struct newm_value* function);
bool newm_script_cancel(int id);
bool newm_script_exec(struct newm_layout* layout, const char* command, struct newm_value* function); // Given output and exit status
pid_t newm_script_spawn(struct newm_layout* layout, const char* command); // The event program tells when it ends. Negative if not started
void newm_script_tell(struct newm_layout* layout, const char* event, struct newm_value* argument); // Consumed, possibly NULL
void newm_script_tell_view(struct newm_view* view, const char* event);
void newm_script_tell_closed(struct newm_view* view); // While title and app_id are still known
void newm_script_finish(void);

/*
 * bus.c - D-Bus
 */
struct newm_bus* newm_bus_create(struct newm_layout* layout);
void newm_bus_destroy(struct newm_bus* bus);
void newm_bus_auth(struct newm_bus* bus);
void newm_bus_locked(struct newm_bus* bus); // The computer may sleep now

/*
 * helpers.c - backlight, on screen display, volume
 */
struct newm_value* newm_helper_action(const char* name, size_t argc, struct newm_value* const* argv);
bool newm_helper_exists(const char* name);
void newm_helpers_finish(void);

#endif
