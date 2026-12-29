#define _GNU_SOURCE

#include <errno.h>
#include <json.h>
#include <math.h>
#include <signal.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>
#include <libinput.h>
#include <wlr/backend/libinput.h>
#include <wlr/interfaces/wlr_keyboard.h>
#include <wlr/types/wlr_cursor.h>
#include <wlr/types/wlr_ext_foreign_toplevel_list_v1.h>
#include <wlr/types/wlr_output_layout.h>
#include <wlr/util/log.h>
#include <wlr/version.h>
#include <xkbcommon/xkbcommon.h>

#include "wm/wm.h"
#include "wm/wm_config.h"
#include "wm/wm_cursor.h"
#include "wm/wm_foreign_toplevel.h"
#include "wm/wm_ipc.h"
#include "wm/wm_ipc_sway.h"
#include "wm/wm_keyboard.h"
#include "wm/wm_layout.h"
#include "wm/wm_output.h"
#include "wm/wm_pointer.h"
#include "wm/wm_seat.h"
#include "wm/wm_server.h"
#include "wm/wm_remote.h"
#include "wm/wm_session_lock.h"
#include "wm/wm_tablet.h"
#include "wm/wm_util.h"
#include "wm/wm_view.h"
#include "wm/wm_view_layer.h"
#ifdef WM_HAS_XWAYLAND
#include "wm/wm_view_xwayland.h"
#endif

#define SWAY_HEADER (strlen(WM_IPC_SWAY_MAGIC) + 2 * sizeof(uint32_t))
#define MAX_REQUEST (1 << 16)
#define MAX_PENDING (1 << 22)
#define MAX_ARGS 64
#define MAX_SCALE 10.

#define EVENTS(X) X(WINDOW, "window") X(WORKSPACE, "workspace") X(OUTPUT, "output") X(INPUT, "input") X(LOCK, "lock") X(PROGRAM, "program") X(AGENTS, "agents") X(SHUTDOWN, "shutdown")
#define EVENT_ENUM(constant, name) EVENT_##constant,
#define EVENT_NAME(constant, name) name,
enum { EVENTS(EVENT_ENUM) N_EVENTS };
static const char* const events[] = { EVENTS(EVENT_NAME) };

struct wm_ipc_client {
    struct wl_list link; // wm_ipc::clients
    struct wm_ipc* ipc;
    int fd;
    struct wl_event_source* source;
    uint32_t subscribed;
    bool sway; // See wm_ipc_sway.h

    struct wl_array received;
    struct wl_array pending;
};

/*
 * Description
 */
static void add(struct json_object* object, const char* key, struct json_object* value){
    json_object_object_add(object, key, value);
}

static void add_string(struct json_object* object, const char* key, const char* value){
    add(object, key, value ? json_object_new_string(value) : NULL);
}

static void add_int(struct json_object* object, const char* key, int64_t value){
    add(object, key, json_object_new_int64(value));
}

static void add_bool(struct json_object* object, const char* key, bool value){
    add(object, key, json_object_new_boolean(value));
}

static void add_double(struct json_object* object, const char* key, double value){
    add(object, key, json_object_new_double(value));
}

static struct json_object* describe_box(double x, double y, double width, double height){
    struct json_object* box = json_object_new_object();
    add_int(box, "x", round(x));
    add_int(box, "y", round(y));
    add_int(box, "width", round(width));
    add_int(box, "height", round(height));
    return box;
}

static const char* const transforms[] = {
    [WL_OUTPUT_TRANSFORM_NORMAL] = "normal",
    [WL_OUTPUT_TRANSFORM_90] = "90",
    [WL_OUTPUT_TRANSFORM_180] = "180",
    [WL_OUTPUT_TRANSFORM_270] = "270",
    [WL_OUTPUT_TRANSFORM_FLIPPED] = "flipped",
    [WL_OUTPUT_TRANSFORM_FLIPPED_90] = "flipped-90",
    [WL_OUTPUT_TRANSFORM_FLIPPED_180] = "flipped-180",
    [WL_OUTPUT_TRANSFORM_FLIPPED_270] = "flipped-270",
};
#define N_TRANSFORMS (sizeof(transforms) / sizeof(transforms[0]))

static const char* const subpixels[] = {
    [WL_OUTPUT_SUBPIXEL_UNKNOWN] = "unknown",
    [WL_OUTPUT_SUBPIXEL_NONE] = "none",
    [WL_OUTPUT_SUBPIXEL_HORIZONTAL_RGB] = "rgb",
    [WL_OUTPUT_SUBPIXEL_HORIZONTAL_BGR] = "bgr",
    [WL_OUTPUT_SUBPIXEL_VERTICAL_RGB] = "vrgb",
    [WL_OUTPUT_SUBPIXEL_VERTICAL_BGR] = "vbgr",
};

static struct json_object* query_frontend(const char* name){
    char* json = wm_callback_query(name);
    if(!json) return NULL;
    struct json_object* value = json_tokener_parse(json);
    if(!value) wlr_log(WLR_ERROR, "IPC: Frontend returned invalid JSON for '%s'", name);
    free(json);
    return value;
}

static struct json_object* describe_mode(int width, int height, int refresh){
    struct json_object* mode = json_object_new_object();
    add_int(mode, "width", width);
    add_int(mode, "height", height);
    add_int(mode, "refresh", refresh);
    return mode;
}

static struct wm_output* get_focused_output(struct wm_server* server){
    struct wlr_cursor* cursor = server->wm_seat->wm_cursor->wlr_cursor;
    struct wlr_output* output = wlr_output_layout_output_at(server->wm_layout->wlr_output_layout, cursor->x, cursor->y);
    return output ? wm_layout_find_output(server->wm_layout, -1, output) : NULL;
}

/* workspaces: As returned by the frontend, possibly NULL */
static struct json_object* describe_output(struct wm_output* output, bool focused, struct json_object* workspaces){
    struct wlr_output* wlr_output = output->wlr_output;
    struct json_object* object = json_object_new_object();
    add_string(object, "name", wlr_output->name);
    add_string(object, "make", wlr_output->make);
    add_string(object, "model", wlr_output->model);
    add_string(object, "serial", wlr_output->serial);
    add_string(object, "description", wlr_output->description);
    add_bool(object, "active", !output->disabled);
    add_bool(object, "power", wlr_output->enabled);
    add_bool(object, "focused", focused);

    struct wlr_box box;
    wlr_output_layout_get_box(output->wm_layout->wlr_output_layout, wlr_output, &box);
    add(object, "rect", describe_box(box.x, box.y, box.width, box.height));
    add_double(object, "scale", wlr_output->scale);
    add_string(object, "transform", transforms[wlr_output->transform]);
    add_string(object, "subpixel_hinting", subpixels[wlr_output->subpixel]);

    struct json_object* size = json_object_new_object();
    add_int(size, "width", wlr_output->phys_width);
    add_int(size, "height", wlr_output->phys_height);
    add(object, "physical_size", size);

    add(object, "current_mode", describe_mode(wlr_output->width, wlr_output->height, wlr_output->refresh));
    struct json_object* modes = json_object_new_array();
    struct wlr_output_mode* mode;
    wl_list_for_each(mode, &wlr_output->modes, link){
        struct json_object* it = describe_mode(mode->width, mode->height, mode->refresh);
        add_bool(it, "preferred", mode->preferred);
        json_object_array_add(modes, it);
    }
    add(object, "modes", modes);

    bool adaptive_sync = wlr_output->adaptive_sync_status == WLR_OUTPUT_ADAPTIVE_SYNC_ENABLED;
    add_string(object, "adaptive_sync_status", adaptive_sync ? "enabled" : "disabled");
    add_bool(object, "direct_scanout", output->scanout.active);
    add_bool(object, "allow_tearing", true);
    add_bool(object, "hdr", false);

    struct json_object* features = json_object_new_object();
    add_bool(features, "adaptive_sync", wlr_output->adaptive_sync_supported);
    add_bool(features, "hdr", (wlr_output->supported_primaries & WLR_COLOR_NAMED_PRIMARIES_BT2020) &&
            (wlr_output->supported_transfer_functions & WLR_COLOR_TRANSFER_FUNCTION_ST2084_PQ));
    add(object, "features", features);

    struct json_object* on_output = json_object_new_array();
    size_t n_workspaces = workspaces ? json_object_array_length(workspaces) : 0;
    for(size_t i=0; i<n_workspaces; i++){
        struct json_object* workspace = json_object_array_get_idx(workspaces, i);
        struct json_object* names = json_object_object_get(workspace, "outputs");
        for(size_t j=0; j<json_object_array_length(names); j++){
            if(strcmp(json_object_get_string(json_object_array_get_idx(names, j)), wlr_output->name)) continue;
            json_object_array_add(on_output, json_object_get(json_object_object_get(workspace, "name")));
        }
    }
    add(object, "workspaces", on_output);
    return object;
}

static struct json_object* describe_outputs(struct wm_server* server){
    struct json_object* outputs = json_object_new_array();
    struct json_object* workspaces = query_frontend("workspaces");
    struct wm_output* focused = get_focused_output(server);
    struct wm_output* output;
    wl_list_for_each(output, &server->wm_layout->wm_outputs, link){
        json_object_array_add(outputs, describe_output(output, output == focused, workspaces));
    }
    wl_list_for_each(output, &server->wm_layout->wm_outputs_disabled, link){
        json_object_array_add(outputs, describe_output(output, false, workspaces));
    }
    json_object_put(workspaces);
    return outputs;
}

static const char* get_type(struct wm_view* view){
    if(view->vtable == &wm_view_layer_vtable) return "layer";
#ifdef WM_HAS_XWAYLAND
    if(view->vtable == &wm_view_xwayland_vtable) return "xwayland";
#endif
    return "xdg";
}

static struct json_object* describe_view(struct wm_view* view){
    const char *title, *app_id, *role;
    wm_view_get_info(view, &title, &app_id, &role);
    pid_t pid;
    uid_t uid;
    gid_t gid;
    wm_view_get_credentials(view, &pid, &uid, &gid);
    struct wm_view* parent = wm_view_get_parent(view);

    struct json_object* object = json_object_new_object();
    add_int(object, "id", view->id);
    add_string(object, "title", title);
    add_string(object, "app_id", app_id);
    add_string(object, "role", role);
    add_string(object, "type", get_type(view));
    add_int(object, "pid", pid);
    add(object, "parent", parent ? json_object_new_int64(parent->id) : NULL);

    double x, y, width, height;
    wm_content_get_box(&view->super, &x, &y, &width, &height);
    /* Without shadows drawn by the client */
    double mask_x, mask_y, mask_w, mask_h;
    wm_content_get_mask(&view->super, &mask_x, &mask_y, &mask_w, &mask_h);
    add(object, "rect", describe_box(x + fmax(0., mask_x), y + fmax(0., mask_y), width, height));
    int client_width, client_height;
    wm_view_get_size(view, &client_width, &client_height);
    struct json_object* size = json_object_new_object();
    add_int(size, "width", client_width);
    add_int(size, "height", client_height);
    add(object, "size", size);
    add_double(object, "z_index", wm_content_get_z_index(&view->super));
    add_double(object, "opacity", wm_content_get_opacity(&view->super));

    add_bool(object, "focused", wm_view_is_focused(view));
    add_bool(object, "active", view->super.wm_server->wm_seat->active_window == view->id);
    if(view->foreign_toplevel) add_string(object, "foreign_toplevel_identifier", view->foreign_toplevel->ext_handle->identifier);
    add_bool(object, "fullscreen", wm_view_is_fullscreen(view));
    add_bool(object, "maximized", wm_view_is_maximized(view));
    add_bool(object, "floating", wm_view_is_floating(view));
    add_bool(object, "inhibits_idle", wm_view_is_inhibiting_idle(view));

    struct json_object* outputs = json_object_new_array();
    struct wm_output* output;
    wl_list_for_each(output, &view->super.wm_server->wm_layout->wm_outputs, link){
        if(wm_content_is_on_output(&view->super, output)) json_object_array_add(outputs, json_object_new_string(output->wlr_output->name));
    }
    add(object, "outputs", outputs);
    wm_callback_describe_view(view, object);
    return object;
}

static struct json_object* describe_views(struct wm_server* server, bool layers){
    struct json_object* views = json_object_new_array();
    struct wm_content* content;
    wl_list_for_each(content, &server->wm_contents, link){
        if(!wm_content_is_view(content)) continue;
        struct wm_view* view = wm_cast(wm_view, content);
        if(view->mapped && (view->vtable == &wm_view_layer_vtable) == layers) json_object_array_add(views, describe_view(view));
    }
    return views;
}

static struct json_object* describe_windows(struct wm_server* server){
    struct json_object* windows = describe_views(server, false);
    struct json_object* workspaces = query_frontend("workspaces");
    if(!workspaces) return windows;

    struct json_object* workspace_of = json_object_new_object();
    for(size_t i=0; i<json_object_array_length(workspaces); i++){
        struct json_object* workspace = json_object_array_get_idx(workspaces, i);
        struct json_object* ids = json_object_object_get(workspace, "windows");
        for(size_t j=0; j<json_object_array_length(ids); j++){
            add(workspace_of, json_object_get_string(json_object_array_get_idx(ids, j)), json_object_get(json_object_object_get(workspace, "name")));
        }
    }
    for(size_t i=0; i<json_object_array_length(windows); i++){
        struct json_object* window = json_object_array_get_idx(windows, i);
        const char* id = json_object_get_string(json_object_object_get(window, "id"));
        add(window, "workspace", json_object_get(json_object_object_get(workspace_of, id)));
    }
    json_object_put(workspace_of);
    json_object_put(workspaces);
    return windows;
}

static struct json_object* describe_active_window(struct wm_server* server){
    struct json_object* windows = describe_windows(server);
    struct json_object* active = NULL;
    for(size_t i=0; i<json_object_array_length(windows) && !active; i++){
        struct json_object* window = json_object_array_get_idx(windows, i);
        if(json_object_get_boolean(json_object_object_get(window, "focused"))) active = json_object_get(window);
    }
    json_object_put(windows);
    return active;
}

static const char* const input_types[] = {
    [WLR_INPUT_DEVICE_KEYBOARD] = "keyboard",
    [WLR_INPUT_DEVICE_POINTER] = "pointer",
    [WLR_INPUT_DEVICE_TOUCH] = "touch",
    [WLR_INPUT_DEVICE_TABLET] = "tablet_tool",
    [WLR_INPUT_DEVICE_TABLET_PAD] = "tablet_pad",
    [WLR_INPUT_DEVICE_SWITCH] = "switch",
};

static struct json_object* describe_libinput(struct libinput_device* device){
    struct json_object* object = json_object_new_object();
    if(libinput_device_config_tap_get_finger_count(device) > 0){
        add_bool(object, "tap", libinput_device_config_tap_get_enabled(device) == LIBINPUT_CONFIG_TAP_ENABLED);
    }
    if(libinput_device_config_scroll_has_natural_scroll(device)){
        add_bool(object, "natural_scroll", libinput_device_config_scroll_get_natural_scroll_enabled(device));
    }
    if(libinput_device_config_accel_is_available(device)){
        add_double(object, "accel_speed", libinput_device_config_accel_get_speed(device));
        add_string(object, "accel_profile", libinput_device_config_accel_get_profile(device) == LIBINPUT_CONFIG_ACCEL_PROFILE_FLAT ? "flat" : "adaptive");
    }
    if(libinput_device_config_left_handed_is_available(device)){
        add_bool(object, "left_handed", libinput_device_config_left_handed_get(device));
    }
    if(libinput_device_config_dwt_is_available(device)){
        add_bool(object, "disable_while_typing", libinput_device_config_dwt_get_enabled(device) == LIBINPUT_CONFIG_DWT_ENABLED);
    }
    return object;
}

static struct json_object* describe_input(struct wlr_input_device* device){
    struct json_object* object = json_object_new_object();
    unsigned vendor = 0, product = 0;
    struct libinput_device* libinput = wlr_input_device_is_libinput(device) ? wlr_libinput_get_device_handle(device) : NULL;
    if(libinput){
        vendor = libinput_device_get_id_vendor(libinput);
        product = libinput_device_get_id_product(libinput);
    }

    const char* name = device->name ? device->name : "";
    char* identifier;
    if(asprintf(&identifier, "%u:%u:%s", vendor, product, name) >= 0){
        for(char* at=identifier; *at; at++) if(*at == ' ') *at = '_';
        add_string(object, "identifier", identifier);
        free(identifier);
    }
    add_string(object, "name", name);
    add_string(object, "type", input_types[device->type]);
    add_int(object, "vendor", vendor);
    add_int(object, "product", product);

    if(device->type == WLR_INPUT_DEVICE_KEYBOARD){
        struct wlr_keyboard* keyboard = wlr_keyboard_from_input_device(device);
        add_int(object, "repeat_rate", keyboard->repeat_info.rate);
        add_int(object, "repeat_delay", keyboard->repeat_info.delay);
        if(keyboard->keymap){
            struct json_object* layouts = json_object_new_array();
            xkb_layout_index_t n_layouts = xkb_keymap_num_layouts(keyboard->keymap);
            for(xkb_layout_index_t i=0; i<n_layouts; i++){
                const char* layout = xkb_keymap_layout_get_name(keyboard->keymap, i);
                json_object_array_add(layouts, json_object_new_string(layout ? layout : ""));
            }
            add(object, "xkb_layout_names", layouts);
            add_int(object, "xkb_active_layout_index", keyboard->modifiers.group);
            add_string(object, "xkb_active_layout_name", xkb_keymap_layout_get_name(keyboard->keymap, keyboard->modifiers.group));
        }
    }
    if(libinput) add(object, "libinput", describe_libinput(libinput));
    return object;
}

static void append_input(struct wlr_input_device* device, void* inputs){
    json_object_array_add(inputs, describe_input(device));
}

static struct json_object* describe_inputs(struct wm_server* server){
    struct json_object* inputs = json_object_new_array();
    struct wm_keyboard* keyboard;
    wl_list_for_each(keyboard, &server->wm_seat->wm_keyboards, link) json_object_array_add(inputs, describe_input(keyboard->wlr_input_device));
    struct wm_pointer* pointer;
    wl_list_for_each(pointer, &server->wm_seat->wm_pointers, link) json_object_array_add(inputs, describe_input(pointer->wlr_input_device));
    wm_tablet_manager_for_each_device(server->wm_seat->wm_tablet_manager, append_input, inputs);
    return inputs;
}

static struct json_object* describe_seats(struct wm_server* server){
    struct wlr_seat* wlr_seat = server->wm_seat->wlr_seat;
    struct json_object* seat = json_object_new_object();
    add_string(seat, "name", wlr_seat->name);
    add_int(seat, "capabilities", wlr_seat->capabilities);
    struct json_object* active = describe_active_window(server);
    add(seat, "focus", active ? json_object_get(json_object_object_get(active, "id")) : NULL);
    json_object_put(active);
    add(seat, "devices", describe_inputs(server));

    struct json_object* seats = json_object_new_array();
    json_object_array_add(seats, seat);
    return seats;
}

static struct json_object* describe_cursor(struct wm_server* server){
    struct wm_cursor* cursor = server->wm_seat->wm_cursor;
    struct wm_output* output = get_focused_output(server);
    struct json_object* object = json_object_new_object();
    add_double(object, "x", cursor->wlr_cursor->x);
    add_double(object, "y", cursor->wlr_cursor->y);
    add_bool(object, "visible", cursor->cursor_visible);
    add_string(object, "output", output ? output->wlr_output->name : NULL);
    return object;
}

static struct json_object* describe_lock(struct wm_server* server){
    struct json_object* object = json_object_new_object();
    add_bool(object, "locked", server->wm_session_lock->active || wm_server_is_locked(server));
    return object;
}

static struct json_object* describe_version(struct wm_server* server){
    struct json_object* object = json_object_new_object();
    add_string(object, "version", NEWM_CORE_VERSION);
    add_string(object, "wlroots", WLR_VERSION_STR);
    add_int(object, "pid", getpid());
    add_string(object, "wayland_display", getenv("WAYLAND_DISPLAY"));
    add_string(object, "x11_display", getenv("DISPLAY"));
    return object;
}

static const struct {
    const char* name;
    struct json_object* (*describe)(struct wm_server*);
} queries[] = {
    { "outputs", describe_outputs },
    { "windows", describe_windows },
    { "active-window", describe_active_window },
    { "inputs", describe_inputs },
    { "seats", describe_seats },
    { "cursor", describe_cursor },
    { "locked", describe_lock },
    { "version", describe_version },
};

/*
 * Commands: Return true on success, message (possibly NULL) is owned by the caller
 */
static bool fail(char** message, const char* format, ...) __attribute__((format(printf, 2, 3)));
static bool fail(char** message, const char* format, ...){
    va_list args;
    va_start(args, format);
    if(vasprintf(message, format, args) < 0) *message = NULL;
    va_end(args);
    return false;
}

static bool parse_number(const char* string, double* number){
    char* end;
    *number = strtod(string, &end);
    return end != string && !*end && isfinite(*number);
}

static bool parse_int(const char* string, int* number){
    double value;
    if(!parse_number(string, &value) || fabs(value) >= -WM_CONFIG_POS_MIN || value != trunc(value)) return false;
    *number = value;
    return true;
}

/* current is what toggle refers to */
static bool parse_switch(const char* string, bool current, bool* on){
    if(!strcmp(string, "on")) *on = true;
    else if(!strcmp(string, "off")) *on = false;
    else if(!strcmp(string, "toggle")) *on = !current;
    else return false;
    return true;
}

static bool set_adaptive_sync(struct wlr_output* output, bool on){
    struct wlr_output_state state;
    wlr_output_state_init(&state);
    wlr_output_state_set_adaptive_sync_enabled(&state, on);
    bool success = wlr_output_commit_state(output, &state);
    wlr_output_state_finish(&state);
    return success;
}

struct output_request {
    struct wm_config_output config;
    bool reconfigure;
    int power; // -1: Leave alone
    int adaptive_sync; // -1: Leave alone
};

static bool parse_output_request(struct wlr_output* output, struct output_request* request, size_t argc, const char** argv, char** message){
    for(size_t i=0; i<argc; i++){
        const char* setting = argv[i];
        const char* value = i + 1 < argc ? argv[i + 1] : "";
        bool on;
        if(!strcmp(setting, "enable") || !strcmp(setting, "disable")){
            request->config.disabled = !strcmp(setting, "disable");
            request->reconfigure = true;
        }else if(!strcmp(setting, "power") || !strcmp(setting, "dpms")){
            if(!parse_switch(value, output->enabled, &on)) return fail(message, "power: Expected on, off or toggle");
            request->power = on;
            i++;
        }else if(!strcmp(setting, "adaptive-sync") || !strcmp(setting, "adaptive_sync")){
            if(!parse_switch(value, output->adaptive_sync_status == WLR_OUTPUT_ADAPTIVE_SYNC_ENABLED, &on)) return fail(message, "adaptive-sync: Expected on, off or toggle");
            if(on && !output->adaptive_sync_supported) return fail(message, "%s does not support adaptive sync", output->name);
            request->adaptive_sync = on;
            i++;
        }else if(!strcmp(setting, "mode") || !strcmp(setting, "resolution")){
            if(!wm_config_parse_mode(value, &request->config)) return fail(message, "mode: Expected <width>x<height>[@<rate>]");
            struct wlr_output_mode* mode = wm_output_find_mode(output, &request->config);
            if(!mode && !wl_list_empty(&output->modes)) return fail(message, "%s does not support %s", output->name, value);
            if(mode) request->config.mHz = mode->refresh;
            request->reconfigure = true;
            i++;
        }else if(!strcmp(setting, "scale")){
            if(!parse_number(value, &request->config.scale) || request->config.scale <= 0. || request->config.scale > MAX_SCALE) return fail(message, "scale: Expected a number up to %g", MAX_SCALE);
            request->reconfigure = true;
            i++;
        }else if(!strcmp(setting, "position") || !strcmp(setting, "pos")){
            if(i + 2 >= argc || !parse_int(argv[i + 1], &request->config.pos_x) || !parse_int(argv[i + 2], &request->config.pos_y)) return fail(message, "position: Expected <x> <y>");
            request->reconfigure = true;
            i += 2;
        }else if(!strcmp(setting, "transform")){
            size_t transform = 0;
            while(transform < N_TRANSFORMS && strcmp(transforms[transform], value)) transform++;
            if(transform == N_TRANSFORMS) return fail(message, "transform: Expected normal, 90, 180, 270, flipped, flipped-90, flipped-180 or flipped-270");
            request->config.transform = transform;
            request->reconfigure = true;
            i++;
        }else{
            return fail(message, "Unknown setting '%s', expected enable, disable, power, mode, scale, position, transform or adaptive-sync", setting);
        }
    }
    return true;
}

static struct wm_output* find_output(struct wm_layout* layout, const char* name){
    struct wm_output* output;
    if(!strcmp(name, "active")) return get_focused_output(layout->wm_server);
    wl_list_for_each(output, &layout->wm_outputs, link) if(strcmp(name, "*") && wm_config_names_output(name, output->wlr_output->name, output->description)) return output;
    wl_list_for_each(output, &layout->wm_outputs_disabled, link) if(strcmp(name, "*") && wm_config_names_output(name, output->wlr_output->name, output->description)) return output;
    return NULL;
}

static bool fail_output(struct wm_layout* layout, const char* name, char** message){
    size_t size;
    FILE* stream = open_memstream(message, &size);
    if(!stream) return false;
    fprintf(stream, "Unknown output '%s', expected active", name);
    struct wm_output* output;
    wl_list_for_each(output, &layout->wm_outputs, link) fprintf(stream, ", %s", output->wlr_output->name);
    wl_list_for_each(output, &layout->wm_outputs_disabled, link) fprintf(stream, ", %s", output->wlr_output->name);
    fclose(stream);
    return false;
}

/* As if it had been configured that way, i.e. valid until the configuration is reloaded */
static bool command_output(struct wm_server* server, size_t argc, const char** argv, char** message){
    if(argc < 2) return fail(message, "Expected output <name> <setting> [<value>] ..");
    struct wm_output* output = find_output(server->wm_layout, argv[0]);
    if(!output) return fail_output(server->wm_layout, argv[0], message);
    if(!strcmp(argv[1], "capture")) return wm_remote_capture_output(output, argc - 2, argv + 2, message);
    if(wm_remote_has_action(argv[1])) return wm_remote_run_at_output(output, argc - 1, argv + 1, message);
    struct wlr_output* wlr_output = output->wlr_output;

    struct output_request request = { .power = -1, .adaptive_sync = -1 };
    struct wm_config_output* config = wm_config_find_output(server->wm_config, wlr_output->name, output->description);
    if(config){
        request.config = *config;
    }else{
        struct wlr_box box;
        wlr_output_layout_get_box(server->wm_layout->wlr_output_layout, wlr_output, &box);
        request.config = (struct wm_config_output){ .scale = wlr_output->scale, .width = wlr_output->width, .height = wlr_output->height,
            .mHz = wlr_output->refresh, .pos_x = box.x, .pos_y = box.y, .transform = wlr_output->transform,
            .adaptive_sync = wlr_output->adaptive_sync_status == WLR_OUTPUT_ADAPTIVE_SYNC_ENABLED };
    }
    if(!parse_output_request(wlr_output, &request, argc - 1, argv + 1, message)) return false;

    if(request.reconfigure){
        config = wm_config_own_output(server->wm_config, wlr_output);
        memcpy(request.config.name, config->name, sizeof(config->name));
        request.config.link = config->link;
        *config = request.config;
        wm_layout_reconfigure(server->wm_layout);
        if(config->disabled && !output->disabled){
            config->disabled = false;
            return fail(message, "%s is the only output left, it stays on", wlr_output->name);
        }
    }
    if(request.adaptive_sync >= 0){
        if(!set_adaptive_sync(wlr_output, request.adaptive_sync)) return fail(message, "Could not change adaptive sync of %s", wlr_output->name);
        if(config) wm_config_own_output(server->wm_config, wlr_output)->adaptive_sync = request.adaptive_sync;
    }
    if(request.power >= 0){
        if(output->disabled) return fail(message, "%s is disabled", wlr_output->name);
        wm_output_set_power(output, request.power);
        if(wlr_output->enabled != request.power) return fail(message, "Could not turn %s %s", wlr_output->name, request.power ? "on" : "off");
    }
    return true;
}

static struct wm_view* find_view(struct wm_server* server, const char* selector){
    double id = 0.;
    bool is_id = parse_number(selector, &id);
    struct wm_content* content;
    wl_list_for_each(content, &server->wm_contents, link){
        if(!wm_content_is_view(content)) continue;
        struct wm_view* view = wm_cast(wm_view, content);
        if(!view->mapped || (view->vtable == &wm_view_layer_vtable && !is_id)) continue;

        const char *title, *app_id, *role;
        wm_view_get_info(view, &title, &app_id, &role);
        if(is_id ? view->id == id :
                (!strcmp(selector, "active") && wm_view_is_focused(view)) ||
                (!strncmp(selector, "app:", 4) && app_id && !strcasecmp(app_id, selector + 4)) ||
                (!strncmp(selector, "title:", 6) && title && strcasestr(title, selector + 6))) return view;
    }
    return NULL;
}

static bool command_window(struct wm_server* server, size_t argc, const char** argv, char** message){
    if(argc < 2) return fail(message, "Expected window <id>|active|app:<app_id>|title:<text> focus|close|kill|fullscreen [on|off|toggle]|" WM_REMOTE_ACTIONS);
    struct wm_view* view = find_view(server, argv[0]);
    if(!view) return fail(message, "Unknown window '%s'", argv[0]);

    if(wm_remote_has_action(argv[1])) return wm_remote_run(view, argc - 1, argv + 1, message);
    if(!strcmp(argv[1], "focus")){
        wm_callback_view_event(view, "request_activate");
    }else if(!strcmp(argv[1], "close")){
        wm_view_request_close(view);
    }else if(!strcmp(argv[1], "kill")){
        pid_t pid;
        uid_t uid;
        gid_t gid;
        wm_view_get_credentials(view, &pid, &uid, &gid);
        if(pid <= 1 || pid == getpid()) return fail(message, "Process of the window is unknown");
        if(kill(pid, SIGKILL)) return fail(message, "Could not kill %d: %s", (int)pid, strerror(errno));
    }else if(!strcmp(argv[1], "fullscreen")){
        bool on;
        if(!parse_switch(argc > 2 ? argv[2] : "toggle", wm_view_is_fullscreen(view), &on)) return fail(message, "fullscreen: Expected on, off or toggle");
        wm_callback_view_event(view, on ? "request_fullscreen" : "request_nofullscreen");
    }else{
        return fail(message, "Unknown action '%s', expected focus|close|kill|fullscreen|" WM_REMOTE_ACTIONS, argv[1]);
    }
    return true;
}

static bool command_cursor(struct wm_server* server, size_t argc, const char** argv, char** message){
    int x, y;
    if(argc != 2 || !parse_int(argv[0], &x) || !parse_int(argv[1], &y)) return fail(message, "Expected cursor <x> <y>");
    wm_cursor_set_position(server->wm_seat->wm_cursor, x, y);
    return true;
}

static bool switch_layout(struct wm_server* server, const char* target, char** message){
    struct wm_keyboard* keyboard;
    wl_list_for_each(keyboard, &server->wm_seat->wm_keyboards, link){
        struct wlr_keyboard* wlr_keyboard = keyboard->wlr_keyboard;
        int n_layouts = wlr_keyboard->keymap ? xkb_keymap_num_layouts(wlr_keyboard->keymap) : 0;
        if(n_layouts == 0) continue;

        int layout = wlr_keyboard->modifiers.group;
        if(!strcmp(target, "next")) layout = (layout + 1) % n_layouts;
        else if(!strcmp(target, "prev")) layout = (layout + n_layouts - 1) % n_layouts;
        else if(!parse_int(target, &layout) || layout < 0) return fail(message, "layout: Expected next, prev or an index");
        if(layout >= n_layouts) return fail(message, "There are only %d layouts", n_layouts);

        struct wlr_keyboard_modifiers* modifiers = &wlr_keyboard->modifiers;
        wlr_keyboard_notify_modifiers(wlr_keyboard, modifiers->depressed, modifiers->latched, modifiers->locked, layout);
    }
    return true;
}

static bool command_input(struct wm_server* server, size_t argc, const char** argv, char** message){
    if(argc != 2) return fail(message, "Expected input tap|natural-scroll|focus-follows-mouse|layout|xkb-model|xkb-layout|xkb-variant|xkb-options <value>");
    struct wm_config* config = server->wm_config;
    if(!strcmp(argv[0], "layout")) return switch_layout(server, argv[1], message);

    const struct { const char* name; char* value; } strings[] = {
        { "xkb-model", config->xkb_model }, { "xkb-layout", config->xkb_layout },
        { "xkb-variant", config->xkb_variant }, { "xkb-options", config->xkb_options } };
    for(size_t i=0; i<sizeof(strings) / sizeof(strings[0]); i++){
        if(strcmp(argv[0], strings[i].name)) continue;
        if(strlen(argv[1]) >= WM_CONFIG_STRLEN) return fail(message, "Too long");
        char previous[WM_CONFIG_STRLEN];
        strcpy(previous, strings[i].value);
        strcpy(strings[i].value, argv[1]);
        struct xkb_keymap* keymap = wm_keyboard_create_keymap(config);
        xkb_keymap_unref(keymap);
        if(!keymap){
            strcpy(strings[i].value, previous);
            return fail(message, "There is no such keymap");
        }
        wm_seat_reconfigure(server->wm_seat);
        return true;
    }

    bool on;
    if(!strcmp(argv[0], "tap") && parse_switch(argv[1], config->tap_to_click, &on)) config->tap_to_click = on;
    else if(!strcmp(argv[0], "natural-scroll") && parse_switch(argv[1], config->natural_scroll, &on)) config->natural_scroll = on;
    else if(!strcmp(argv[0], "focus-follows-mouse") && parse_switch(argv[1], config->focus_follows_mouse, &on)) config->focus_follows_mouse = on;
    else return fail(message, "Unknown setting '%s %s'", argv[0], argv[1]);
    wm_seat_reconfigure(server->wm_seat);
    return true;
}

static const struct {
    const char* name;
    bool (*run)(struct wm_server*, size_t argc, const char** argv, char** message);
} commands[] = {
    { "output", command_output },
    { "window", command_window },
    { "cursor", command_cursor },
    { "input", command_input },
    { "keyboard", wm_remote_run_keyboard },
    { "clipboard", wm_remote_read_clipboard },
};

bool wm_ipc_run(struct wm_server* server, size_t argc, const char** argv, char** message){
    for(size_t i=0; i<sizeof(commands) / sizeof(commands[0]); i++){
        if(!strcmp(commands[i].name, argv[0])) return (*commands[i].run)(server, argc - 1, argv + 1, message);
    }
    return wm_callback_command(argc, argv, message);
}

/*
 * Clients
 */
static void client_destroy(struct wm_ipc_client* client){
    wl_list_remove(&client->link);
    wl_event_source_remove(client->source);
    close(client->fd);
    wl_array_release(&client->received);
    wl_array_release(&client->pending);

    struct wm_ipc* ipc = client->ipc;
    free(client);
    ipc->subscribed = 0;
    wl_list_for_each(client, &ipc->clients, link) ipc->subscribed |= client->subscribed;
}

static void consume(struct wl_array* array, size_t n){
    array->size -= n;
    memmove(array->data, (char*)array->data + n, array->size);
}

/* Called while handling requests or iterating clients: Closes the connection only, client_handle_event cleans up */
static void client_flush(struct wm_ipc_client* client){
    size_t sent = 0;
    while(sent < client->pending.size){
        ssize_t n = send(client->fd, (char*)client->pending.data + sent, client->pending.size - sent, MSG_NOSIGNAL | MSG_DONTWAIT);
        if(n < 0 && errno == EINTR) continue;
        if(n < 0 && errno != EAGAIN) shutdown(client->fd, SHUT_RDWR);
        if(n < 0) break;
        sent += n;
    }
    consume(&client->pending, sent);

    if(client->pending.size > MAX_PENDING){
        wlr_log(WLR_INFO, "IPC: Client does not read, dropping it");
        client->pending.size = 0;
        shutdown(client->fd, SHUT_RDWR);
    }
    wl_event_source_fd_update(client->source, WL_EVENT_READABLE | (client->pending.size > 0 ? WL_EVENT_WRITABLE : 0));
}

static void client_send(struct wm_ipc_client* client, struct json_object* object){
    size_t length;
    const char* json = json_object_to_json_string_length(object, JSON_C_TO_STRING_PLAIN | JSON_C_TO_STRING_NOSLASHESCAPE, &length);
    char* target = json ? wl_array_add(&client->pending, length + 1) : NULL;
    if(!target){
        shutdown(client->fd, SHUT_RDWR);
        return;
    }
    memcpy(target, json, length);
    target[length] = '\n';
    client_flush(client);
}

static void client_send_sway(void* data, uint32_t type, struct json_object* payload){
    struct wm_ipc_client* client = data;
    size_t length;
    const char* json = json_object_to_json_string_length(payload, JSON_C_TO_STRING_PLAIN | JSON_C_TO_STRING_NOSLASHESCAPE, &length);
    char* target = json ? wl_array_add(&client->pending, SWAY_HEADER + length) : NULL;
    if(!target){
        shutdown(client->fd, SHUT_RDWR);
        return;
    }
    uint32_t header[] = { length, type };
    memcpy(target, WM_IPC_SWAY_MAGIC, strlen(WM_IPC_SWAY_MAGIC));
    memcpy(target + strlen(WM_IPC_SWAY_MAGIC), header, sizeof(header));
    memcpy(target + SWAY_HEADER, json, length);
    client_flush(client);
}

struct json_object* wm_ipc_query(struct wm_server* server, const char* name, char** error){
    for(size_t i=0; i<sizeof(queries) / sizeof(queries[0]); i++){
        if(!strcmp(queries[i].name, name)) return (*queries[i].describe)(server);
    }
    if(!strcmp(name, "layers")) return describe_views(server, true);

    struct json_object* reply = query_frontend(name);
    if(!reply) fail(error, "Unknown query '%s'", name);
    return reply;
}

static struct json_object* handle_command(struct wm_server* server, struct json_object* words, char** error){
    size_t argc = json_object_array_length(words);
    const char* argv[MAX_ARGS];
    if(argc == 0 || argc > MAX_ARGS){
        fail(error, "Expected 1 to %d words", MAX_ARGS);
        return NULL;
    }
    for(size_t i=0; i<argc; i++){
        struct json_object* word = json_object_array_get_idx(words, i);
        if(!json_object_is_type(word, json_type_string)){
            fail(error, "Expected strings");
            return NULL;
        }
        argv[i] = json_object_get_string(word);
    }

    char* message = NULL;
    bool success = wm_ipc_run(server, argc, argv, &message);
    if(!success){
        *error = message ? message : strdup("Failed");
        return NULL;
    }
    struct json_object* reply = message ? json_object_new_string(message) : NULL;
    free(message);
    return reply;
}

int wm_ipc_find_event(const char* name){
    for(int i=0; i<N_EVENTS; i++) if(!strcmp(events[i], name)) return i;
    return -1;
}

static void handle_subscribe(struct wm_ipc_client* client, struct json_object* names, char** error){
    uint32_t subscribed = 0;
    for(size_t i=0; i<json_object_array_length(names); i++){
        const char* name = json_object_get_string(json_object_array_get_idx(names, i));
        int event = name ? wm_ipc_find_event(name) : -1;
        if(event < 0){
            fail(error, "Unknown event '%s', expected window, workspace, output, input, lock, program or shutdown", name ? name : "");
            return;
        }
        subscribed |= 1u << event;
    }
    client->subscribed |= subscribed;
    client->ipc->subscribed |= subscribed;
}

static void client_handle_request(struct wm_ipc_client* client, const char* line){
    struct json_object* request = json_tokener_parse(line);
    struct json_object *value, *reply = NULL;
    char* error = NULL;
    if(json_object_object_get_ex(request, "query", &value) && json_object_is_type(value, json_type_string)){
        reply = wm_ipc_query(client->ipc->wm_server, json_object_get_string(value), &error);
    }else if(json_object_object_get_ex(request, "command", &value) && json_object_is_type(value, json_type_array)){
        reply = handle_command(client->ipc->wm_server, value, &error);
    }else if(json_object_object_get_ex(request, "subscribe", &value) && json_object_is_type(value, json_type_array)){
        handle_subscribe(client, value, &error);
    }else{
        fail(&error, "Invalid request");
    }

    struct json_object* object = json_object_new_object();
    add_string(object, "type", "reply");
    add_bool(object, "success", !error);
    if(error) add_string(object, "error", error);
    else add(object, "data", reply);
    client_send(client, object);
    json_object_put(object);
    json_object_put(request);
    free(error);
}

/* Return how much has been handled */
static size_t client_handle_sway(struct wm_ipc_client* client){
    const char* start = client->received.data;
    size_t at = 0;
    while(client->received.size - at >= SWAY_HEADER){
        uint32_t header[2]; // Length, type
        memcpy(header, start + at + strlen(WM_IPC_SWAY_MAGIC), sizeof(header));
        if(memcmp(start + at, WM_IPC_SWAY_MAGIC, strlen(WM_IPC_SWAY_MAGIC)) || header[0] > MAX_REQUEST - SWAY_HEADER){
            shutdown(client->fd, SHUT_RDWR);
            return client->received.size;
        }
        if(client->received.size - at - SWAY_HEADER < header[0]) break;

        char* payload = strndup(start + at + SWAY_HEADER, header[0]);
        if(!payload) break;
        uint32_t subscribed = client->subscribed;
        struct json_object* reply = wm_ipc_sway_request(client->ipc->wm_server, header[1], payload, &subscribed);
        free(payload);
        client_send_sway(client, header[1], reply);
        json_object_put(reply);
        client->subscribed = subscribed;
        client->ipc->subscribed |= subscribed;
        at += SWAY_HEADER + header[0];
    }
    return at;
}

static size_t client_handle_lines(struct wm_ipc_client* client, size_t unseen){
    char* start = client->received.data, *end = start + client->received.size;
    char* line = start, *newline = end - unseen;
    while((newline = memchr(newline, '\n', end - newline))){
        *newline++ = '\0';
        client_handle_request(client, line);
        line = newline;
    }
    return line - start;
}

static int client_handle_event(int fd, uint32_t mask, void* data){
    struct wm_ipc_client* client = data;
    if(mask & WL_EVENT_WRITABLE) client_flush(client);
    if(!(mask & (WL_EVENT_READABLE | WL_EVENT_HANGUP | WL_EVENT_ERROR))) return 0;

    char buffer[4096];
    ssize_t n = recv(fd, buffer, sizeof(buffer), MSG_DONTWAIT);
    if(n < 0 && (errno == EAGAIN || errno == EINTR)) return 0;
    char* target = n > 0 && client->received.size + n <= MAX_REQUEST ? wl_array_add(&client->received, n) : NULL;
    if(!target){
        client_destroy(client);
        return 0;
    }
    memcpy(target, buffer, n);

    /* Those of newmctl start with a brace */
    client->sway = *(char*)client->received.data == *WM_IPC_SWAY_MAGIC;
    consume(&client->received, client->sway ? client_handle_sway(client) : client_handle_lines(client, n));
    return 0;
}

static int handle_connection(int fd, uint32_t mask, void* data){
    struct wm_ipc* ipc = data;
    int client_fd = accept4(fd, NULL, NULL, SOCK_CLOEXEC | SOCK_NONBLOCK);
    if(client_fd < 0) return 0;

    struct wm_ipc_client* client = calloc(1, sizeof(struct wm_ipc_client));
    if(client) client->source = wl_event_loop_add_fd(ipc->wm_server->wl_event_loop, client_fd, WL_EVENT_READABLE, client_handle_event, client);
    if(!client || !client->source){
        free(client);
        close(client_fd);
        return 0;
    }
    client->ipc = ipc;
    client->fd = client_fd;
    wl_array_init(&client->received);
    wl_array_init(&client->pending);
    wl_list_insert(&ipc->clients, &client->link);
    return 0;
}

/*
 * Events
 */
static bool has_listeners(struct wm_server* server, int event){
    return server->wm_ipc && (server->wm_ipc->subscribed & (1u << event));
}

/* Takes ownership of data */
static void emit(struct wm_ipc* ipc, int event, const char* change, struct json_object* data){
    struct json_object* object = json_object_new_object();
    add_string(object, "type", "event");
    add_string(object, "event", events[event]);
    add_string(object, "change", change);
    add(object, "data", data);
    struct wm_ipc_client* client;
    wl_list_for_each(client, &ipc->clients, link){
        if(!(client->subscribed & (1u << event))) continue;
        if(client->sway) wm_ipc_sway_event(ipc->wm_server, events[event], change, data, client_send_sway, client);
        else client_send(client, object);
    }
    json_object_put(object);
}

void wm_ipc_window_event(struct wm_view* view, const char* change){
    struct wm_server* server = view->super.wm_server;
    if(has_listeners(server, EVENT_WINDOW)) emit(server->wm_ipc, EVENT_WINDOW, change, describe_view(view));
}

static void send_output_event(void* data){
    struct wm_ipc* ipc = data;
    ipc->output_event = NULL;
    emit(ipc, EVENT_OUTPUT, "change", describe_outputs(ipc->wm_server));
}

void wm_ipc_output_event(struct wm_server* server){
    if(!has_listeners(server, EVENT_OUTPUT) || server->wm_ipc->output_event) return;
    server->wm_ipc->output_event = wl_event_loop_add_idle(server->wl_event_loop, send_output_event, server->wm_ipc);
}

void wm_ipc_input_event(struct wm_server* server, struct wlr_input_device* device, const char* change){
    if(has_listeners(server, EVENT_INPUT)) emit(server->wm_ipc, EVENT_INPUT, change, describe_input(device));
}

void wm_ipc_lock_event(struct wm_server* server){
    if(has_listeners(server, EVENT_LOCK)) emit(server->wm_ipc, EVENT_LOCK, "change", describe_lock(server));
}

bool wm_ipc_has_listeners(struct wm_server* server, const char* event){
    int index = wm_ipc_find_event(event);
    return index >= 0 && has_listeners(server, index);
}

bool wm_ipc_emit(struct wm_server* server, const char* event, const char* change, const char* json){
    int index = wm_ipc_find_event(event);
    if(index < 0) return false;
    if(!has_listeners(server, index)) return true;
    enum json_tokener_error error;
    struct json_object* data = json_tokener_parse_verbose(json, &error);
    if(error != json_tokener_success) return false;
    emit(server->wm_ipc, index, change, data);
    return true;
}

/*
 * Class implementation
 */
static const char* const variables[] = { "NEWMCTL_SOCKET", "SWAYSOCK", "I3SOCK", "SCROLLSOCK" };

void wm_ipc_init(struct wm_ipc* ipc, struct wm_server* server){
    ipc->wm_server = server;
    ipc->fd = -1;
    wl_list_init(&ipc->clients);
}

void wm_ipc_open(struct wm_ipc* ipc){
    const char* directory = getenv("XDG_RUNTIME_DIR");
    struct sockaddr_un address = { .sun_family = AF_UNIX };
    int length = directory ? snprintf(address.sun_path, sizeof(address.sun_path), "%s/newmctl-%d.sock", directory, (int)getpid()) : -1;
    if(length < 0 || (size_t)length >= sizeof(address.sun_path)){
        wlr_log(WLR_ERROR, "IPC: XDG_RUNTIME_DIR is not usable, newmctl will not work");
        return;
    }

    /* Left by a process with the same id */
    unlink(address.sun_path);
    ipc->fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
    mode_t previous = umask(0177);
    bool success = ipc->fd >= 0 && !bind(ipc->fd, (struct sockaddr*)&address, sizeof(address)) && !listen(ipc->fd, 16);
    umask(previous);
    if(success) ipc->source = wl_event_loop_add_fd(ipc->wm_server->wl_event_loop, ipc->fd, WL_EVENT_READABLE, handle_connection, ipc);
    if(!ipc->source){
        wlr_log_errno(WLR_ERROR, "IPC: Could not open %s, newmctl will not work", address.sun_path);
        if(ipc->fd >= 0) close(ipc->fd);
        ipc->fd = -1;
        return;
    }
    ipc->path = strdup(address.sun_path);
    for(size_t i=0; i<sizeof(variables) / sizeof(variables[0]); i++) setenv(variables[i], address.sun_path, true);
}

void wm_ipc_destroy(struct wm_ipc* ipc){
    if(ipc->output_event) wl_event_source_remove(ipc->output_event);
    emit(ipc, EVENT_SHUTDOWN, "exit", NULL);

    struct wm_ipc_client *client, *tmp;
    wl_list_for_each_safe(client, tmp, &ipc->clients, link) client_destroy(client);
    if(ipc->fd < 0) return;
    wl_event_source_remove(ipc->source);
    close(ipc->fd);
    unlink(ipc->path);
    free(ipc->path);
    for(size_t i=0; i<sizeof(variables) / sizeof(variables[0]); i++) unsetenv(variables[i]);
}
