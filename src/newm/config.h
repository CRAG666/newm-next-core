#ifndef NEWM_CONFIG_H
#define NEWM_CONFIG_H

#include "newm/newm.h"

#define NEWM_OWN_PANEL "alacritty -e " NEWM_BINDIR "/newm-panel "

/*
 * Every key of the configuration: member, path, default. Looked up once when loading, from then on it is a plain struct.
 * TRISTATE is -1 if not given. OPTIONAL is a string, or false for NULL: whatever it stands for is not used. VALUE is anything else, like functions and lists.
 */
#define NEWM_CONFIG_KEYS(NUMBER, BOOL, TRISTATE, STRING, OPTIONAL, VALUE) \
    VALUE(outputs, "outputs") \
    VALUE(core, "wm") \
    VALUE(key_bindings, "key_bindings") \
    VALUE(on_startup, "on_startup") \
    VALUE(on_reconfigure, "on_reconfigure") \
    VALUE(synchronous_update, "synchronous_update") \
    STRING(greeter_user, "greeter_user", "greeter") \
    BOOL(lock_on_wakeup, "lock_on_wakeup", true) \
    BOOL(enable_unlock_command, "enable_unlock_command", true) \
    NUMBER(anim_time, "anim_time", .3) \
    NUMBER(blend_time, "blend_time", 1.) \
    VALUE(anim_curve, "anim_curve") \
    NUMBER(anim_squash, "anim_squash", 0.) \
    NUMBER(corner_radius, "corner_radius", 18.) \
    NUMBER(size_adjustment, "interpolation.size_adjustment", .5) \
    BOOL(camera_enabled, "camera.enabled", true) \
    NUMBER(camera_strength, "camera.strength", .35) \
    NUMBER(camera_min_scale, "camera.min_scale", .45) \
    NUMBER(camera_slowdown, "camera.slowdown", .25) \
    VALUE(idle_times, "energy.idle_times") \
    VALUE(idle_callback, "energy.idle_callback") \
    OPTIONAL(suspend_command, "energy.suspend_command", "systemctl suspend") \
    OPTIONAL(background_path, "background.path", NEWM_DATADIR "/wallpaper.jpg") \
    BOOL(background_anim, "background.anim", true) \
    NUMBER(background_time_scale, "background.time_scale", .15) \
    NUMBER(background_depth, "background.depth", 0.) \
    STRING(background_transition, "background.transition", "fade") \
    NUMBER(background_transition_time, "background.transition_time", 1.) \
    NUMBER(view_corner_radius, "view.corner_radius", 12.) \
    NUMBER(view_padding, "view.padding", 6.) \
    NUMBER(view_fullscreen_padding, "view.fullscreen_padding", 0.) \
    NUMBER(view_border_ws_switch, "view.border_ws_switch", 10.) \
    VALUE(view_rules, "view.rules") \
    BOOL(view_floating_min_size, "view.floating_min_size", true) \
    BOOL(view_accept_fullscreen, "view.accept_fullscreen", true) \
    BOOL(view_send_fullscreen, "view.send_fullscreen", true) \
    BOOL(view_sticky_fullscreen, "view.sticky_fullscreen", false) \
    BOOL(shadow_enabled, "view.shadow.enabled", true) \
    NUMBER(shadow_size, "view.shadow.size", 14.) \
    VALUE(shadow_offset, "view.shadow.offset") \
    VALUE(shadow_color, "view.shadow.color") \
    BOOL(ssd_enabled, "view.ssd.enabled", true) \
    NUMBER(ssd_width, "view.ssd.width", 2.) \
    VALUE(ssd_color, "view.ssd.color") \
    BOOL(focus_enabled, "focus.enabled", true) \
    NUMBER(focus_distance, "focus.distance", 4.) \
    NUMBER(focus_width, "focus.width", 2.) \
    NUMBER(focus_anim_time, "focus.anim_time", .3) \
    BOOL(focus_animate_on_change, "focus.animate_on_change", false) \
    VALUE(focus_color, "focus.color") \
    VALUE(focus_primary, "focus.gradient.primary") \
    VALUE(focus_secondary, "focus.gradient.secondary") \
    NUMBER(focus_angle, "focus.gradient.angle", 0.) \
    NUMBER(focus_turn, "focus.gradient.turn", 180.) \
    NUMBER(focus_turn_time, "focus.gradient.turn_time", .8) \
    BOOL(focus_loop, "focus.gradient.loop", false) \
    NUMBER(focus_loop_time, "focus.gradient.loop_time", 6.) \
    BOOL(focus_reactive, "focus.reactive", false) \
    NUMBER(focus_reactive_distance, "focus.reactive_distance", 200.) \
    NUMBER(focus_reactive_strength, "focus.reactive_strength", 1.) \
    NUMBER(blocks_far, "blocks.far", 3.) \
    VALUE(blocks_colors, "blocks.colors") \
    NUMBER(blocks_window_scale, "blocks.window_scale", .82) \
    NUMBER(blocks_gap, "blocks.gap", 8.) \
    NUMBER(blocks_width, "blocks.width", 3.) \
    NUMBER(blocks_radius, "blocks.radius", 16.) \
    NUMBER(blocks_fill, "blocks.fill", .75) \
    NUMBER(blocks_tint, "blocks.tint", .45) \
    NUMBER(blocks_inactive, "blocks.inactive", .7) \
    NUMBER(blocks_nearby, "blocks.nearby", 0.) \
    STRING(blocks_label, "blocks.label", "center") \
    STRING(blocks_font, "blocks.font", "Inter") \
    NUMBER(blocks_font_size, "blocks.font_size", 17.) \
    NUMBER(scratchpad_w, "scratchpad.w", .6) \
    NUMBER(scratchpad_h, "scratchpad.h", .7) \
    BOOL(scratchpad_minimize, "scratchpad.minimize", false) \
    STRING(jump_keys, "jump.keys", "asdfghjkl") \
    VALUE(jump_color, "jump.color") \
    VALUE(jump_text_color, "jump.text_color") \
    STRING(jump_font, "jump.font", "Inter") \
    NUMBER(jump_font_size, "jump.font_size", 28.) \
    NUMBER(jump_radius, "jump.radius", 1000.) \
    NUMBER(lp_freq, "gestures.lp_freq", 60.) \
    NUMBER(lp_inertia, "gestures.lp_inertia", .8) \
    BOOL(gestures_c, "gestures.c.enabled", true) \
    NUMBER(gestures_c_scale, "gestures.c.scale_px", 800.) \
    BOOL(gestures_dbus, "gestures.dbus.enabled", true) \
    BOOL(gestures_evdev, "gestures.pyevdev.enabled", false) \
    NUMBER(two_finger_min_dist, "gestures.pyevdev.two_finger_min_dist", .1) \
    NUMBER(validate_threshold, "gestures.pyevdev.validate_threshold", .02) \
    VALUE(bind_move_resize, "gesture_bindings.move_resize") \
    VALUE(bind_swipe, "gesture_bindings.swipe") \
    VALUE(bind_swipe_to_zoom, "gesture_bindings.swipe_to_zoom") \
    VALUE(bind_launcher, "gesture_bindings.launcher") \
    NUMBER(grid_time_scale, "grid.time_scale", .3) \
    VALUE(grid_throw_ps, "grid.throw_ps") \
    NUMBER(grid_min_dist, "grid.min_dist", .05) \
    NUMBER(move_grid_ovr, "move.grid_ovr", .2) \
    NUMBER(move_grid_m, "move.grid_m", 3.) \
    NUMBER(resize_grid_ovr, "resize.grid_ovr", .1) \
    NUMBER(resize_grid_m, "resize.grid_m", 3.) \
    NUMBER(resize_hyst, "resize.hyst", .2) \
    NUMBER(move_resize_factor, "move_resize.gesture_factor", 2.) \
    NUMBER(swipe_lock_dist, "swipe.lock_dist", .01) \
    NUMBER(swipe_factor, "swipe.gesture_factor", 4.) \
    NUMBER(swipe_grid_ovr, "swipe.grid_ovr", .2) \
    NUMBER(swipe_grid_m, "swipe.grid_m", 1.) \
    NUMBER(zoom_grid_ovr, "swipe_zoom.grid_ovr", .2) \
    NUMBER(zoom_grid_m, "swipe_zoom.grid_m", 1.) \
    NUMBER(zoom_hyst, "swipe_zoom.hyst", .2) \
    NUMBER(zoom_factor, "swipe_zoom.gesture_factor", 4.) \
    OPTIONAL(lock_cmd, "panels.lock.cmd", NEWM_OWN_PANEL "lock") \
    VALUE(lock_action, "panels.lock.action") \
    STRING(lock_cwd, "panels.lock.cwd", NULL) \
    NUMBER(lock_w, "panels.lock.w", .7) \
    NUMBER(lock_h, "panels.lock.h", .6) \
    NUMBER(lock_corner_radius, "panels.lock.corner_radius", 50.) \
    OPTIONAL(launcher_cmd, "panels.launcher.cmd", NEWM_OWN_PANEL "launcher") \
    STRING(launcher_cwd, "panels.launcher.cwd", NULL) \
    NUMBER(launcher_w, "panels.launcher.w", .8) \
    NUMBER(launcher_h, "panels.launcher.h", .8) \
    NUMBER(launcher_corner_radius, "panels.launcher.corner_radius", 0.) \
    NUMBER(launcher_factor, "panels.launcher.gesture_factor", 200.) \
    VALUE(launcher_action, "panels.launcher.action") \
    OPTIONAL(bar_cmd, "panels.bar.cmd", NULL) \
    STRING(bar_cwd, "panels.bar.cwd", NULL) \
    STRING(bar_namespace, "panels.bar.namespace", NULL) \
    TRISTATE(bar_visible_normal, "panels.bar.visible_normal") \
    TRISTATE(bar_visible_fullscreen, "panels.bar.visible_fullscreen") \
    OPTIONAL(top_bar_cmd, "panels.top_bar.cmd", NULL) \
    STRING(top_bar_cwd, "panels.top_bar.cwd", NULL) \
    TRISTATE(top_bar_visible_normal, "panels.top_bar.visible_normal") \
    TRISTATE(top_bar_visible_fullscreen, "panels.top_bar.visible_fullscreen") \
    BOOL(top_bar_native, "panels.top_bar.native.enabled", false) \
    NUMBER(top_bar_height, "panels.top_bar.native.height", 20.) \
    STRING(top_bar_font, "panels.top_bar.native.font", "Source Code Pro for Powerline") \
    NUMBER(top_bar_font_size, "panels.top_bar.native.font_size", 12.) \
    VALUE(top_bar_texts, "panels.top_bar.native.texts") \
    OPTIONAL(bottom_bar_cmd, "panels.bottom_bar.cmd", NULL) \
    STRING(bottom_bar_cwd, "panels.bottom_bar.cwd", NULL) \
    TRISTATE(bottom_bar_visible_normal, "panels.bottom_bar.visible_normal") \
    TRISTATE(bottom_bar_visible_fullscreen, "panels.bottom_bar.visible_fullscreen") \
    BOOL(bottom_bar_native, "panels.bottom_bar.native.enabled", false) \
    NUMBER(bottom_bar_height, "panels.bottom_bar.native.height", 20.) \
    STRING(bottom_bar_font, "panels.bottom_bar.native.font", "Source Code Pro for Powerline") \
    NUMBER(bottom_bar_font_size, "panels.bottom_bar.native.font_size", 12.) \
    VALUE(bottom_bar_texts, "panels.bottom_bar.native.texts") \
    VALUE(launcher_entries, "launcher.entries") \
    VALUE(launcher_shortcuts, "launcher.shortcuts")

struct newm_config {
#define NUMBER(member, path, fallback) double member;
#define BOOL(member, path, fallback) bool member;
#define TRISTATE(member, path) int member;
#define STRING(member, path, fallback) const char* member;
#define OPTIONAL STRING
#define VALUE(member, path) struct newm_value* member;
    NEWM_CONFIG_KEYS(NUMBER, BOOL, TRISTATE, STRING, OPTIONAL, VALUE)
#undef NUMBER
#undef BOOL
#undef TRISTATE
#undef STRING
#undef OPTIONAL
#undef VALUE

    struct newm_value* source; // Owns all of the above
};

/* The one in use, never without values */
extern struct newm_config conf;

/* Takes over the reference to source, possibly NULL for nothing but defaults */
void newm_config_apply(struct newm_value* source);
struct newm_value* newm_config_lookup(const char* path);
const struct newm_value* newm_config_output(const char* connector, const char* description); // Possibly NULL
char* newm_config_describe(void);

struct newm_color { float r, g, b, a; };
struct newm_color newm_color(const struct newm_value* value, const char* fallback);

struct wm_config;
void newm_config_apply_core(struct wm_config* config, bool debug);

#endif
