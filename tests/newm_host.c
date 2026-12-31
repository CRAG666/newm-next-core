/*
 * A frontend without a language: The configuration is JSON. It prints the events given as "log", and evaluates
 * [action, arguments, ..]. An argument "print" is a function, view.rules are the same for every window,
 * and key_bindings print their keys. ["keyboard"] plugs one in
 */
#include <dlfcn.h>
#include <json.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <wlr/types/wlr_cursor.h>
#include <wlr/interfaces/wlr_keyboard.h>

#include "newm/newm.h"
#include "wm/wm.h"
#include "wm/wm_cursor.h"
#include "wm/wm_seat.h"
#include "wm/wm_server.h"

static struct newm_value* print(void* data, size_t argc, struct newm_value* const* argv){
    struct newm_value* line = newm_list();
    newm_list_add(line, newm_string(data));
    for(size_t i=0; i<argc; i++) newm_list_add(line, newm_ref(argv[i]));
    struct json_object* json = newm_to_json(line);
    fprintf(stderr, "PRINT %s\n", json_object_to_json_string(json));
    json_object_put(json);
    newm_unref(line);
    return NULL;
}

static struct newm_value* new_print(const char* name){
    return newm_function(print, free, strdup(name));
}

static struct newm_value* get_constant(void* data, size_t argc, struct newm_value* const* argv){
    return newm_ref(data);
}

static void unref(void* data){
    newm_unref(data);
}

static struct newm_value* load(const char* path, char** error){
    struct json_object* json = json_object_from_file(path);
    if(!json){
        *error = strdup(json_util_get_last_err());
        return NULL;
    }
    struct newm_value* config = newm_from_json(json);
    json_object_put(json);
    struct newm_value* view = newm_get(config, "view"), *rules = newm_get(view, "rules");
    if(rules) newm_table_set(view, "rules", newm_function(get_constant, unref, newm_ref(rules)));
    const struct newm_value* log = newm_get(config, "log");
    for(size_t i=0; i<newm_length(log) && !*error; i++){
        struct newm_value* arguments[] = { newm_at(log, i), new_print(newm_to_string(newm_at(log, i), "")) };
        newm_unref(newm_action("on", 2, arguments, error));
        newm_unref(arguments[1]);
    }
    const struct newm_value* keys = newm_get(config, "key_bindings");
    if(keys){
        struct newm_value* bindings = newm_list();
        for(size_t i=0; i<newm_length(keys); i++){
            struct newm_value* binding = newm_list();
            newm_list_add(binding, newm_ref(newm_at(keys, i)));
            newm_list_add(binding, new_print(newm_to_string(newm_at(keys, i), "")));
            newm_list_add(binding, newm_string("an argument"));
            newm_list_add(bindings, binding);
        }
        newm_table_set(config, "key_bindings", bindings);
    }
    if(!*error) return config;
    newm_unref(config);
    return NULL;
}

/* Three fingers on the touchpad moving by dx, dy, or lifted without arguments */
static void swipe(const struct newm_value* given){
    static bool is_down = false;
    struct wm* wm = get_wm();
    if(newm_length(given) < 3){
        struct wlr_pointer_swipe_end_event end = { 0 };
        wm->callback_gesture_swipe_end(&end);
        is_down = false;
        return;
    }
    struct wlr_pointer_swipe_begin_event begin = { .fingers = 3 };
    struct wlr_pointer_swipe_update_event update = {
        .fingers = 3, .dx = newm_to_number(newm_at(given, 1), 0.), .dy = newm_to_number(newm_at(given, 2), 0.)
    };
    if(!is_down) wm->callback_gesture_swipe_begin(&begin);
    wm->callback_gesture_swipe_update(&update);
    is_down = true;
}

static void move_pointer(const struct newm_value* given){
    struct wlr_cursor* cursor = get_wm()->server->wm_seat->wm_cursor->wlr_cursor;
    double dx = newm_to_number(newm_at(given, 1), 0.), dy = newm_to_number(newm_at(given, 2), 0.);
    static struct wlr_pointer pointer;
    struct wlr_pointer_motion_event event = { .pointer = &pointer, .delta_x = dx, .delta_y = dy, .unaccel_dx = dx, .unaccel_dy = dy };
    wl_signal_emit_mutable(&cursor->events.motion, &event);
}

static void plug_in_keyboard(const struct newm_value* given){
    static const struct wlr_keyboard_impl impl = { .name = "test" };
    static struct wlr_keyboard keyboard;
    wlr_keyboard_init(&keyboard, &impl, "test");
    wm_seat_add_input_device(get_wm()->server->wm_seat, &keyboard.base);
}

static struct newm_value* eval(const char* code, char** error){
    struct json_object* json = json_tokener_parse(code);
    struct newm_value* given = newm_from_json(json), *arguments = newm_list();
    json_object_put(json);
    const char* name = newm_to_string(newm_at(given, 0), "");
    static const struct { const char* name; void (*use)(const struct newm_value* given); } devices[] = {
        { "swipe", swipe }, { "pointer", move_pointer }, { "keyboard", plug_in_keyboard }
    };
    for(size_t i=0; i<sizeof(devices) / sizeof(devices[0]); i++){
        if(strcmp(name, devices[i].name)) continue;
        devices[i].use(given);
        newm_unref(given);
        newm_unref(arguments);
        return NULL;
    }
    for(size_t i=1; i<newm_length(given); i++){
        struct newm_value* item = newm_at(given, i);
        newm_list_add(arguments, strcmp(newm_to_string(item, ""), "print") ? newm_ref(item) : new_print(name));
    }
    struct newm_value* result = newm_action(name, newm_length(arguments), arguments->list.items, error);
    newm_unref(arguments);
    newm_unref(given);
    return result;
}

/* Failing to authenticate for real locks the account of whoever runs the tests */
static void require_fakes(void){
    Dl_info authenticate, own;
    void* used = dlsym(RTLD_DEFAULT, "pam_authenticate");
    if(used && dladdr(used, &authenticate) && dladdr(&print, &own) && authenticate.dli_fbase == own.dli_fbase) return;
    fprintf(stderr, "The fakes are not used\n");
    exit(EXIT_FAILURE);
}

int main(int argc, char** argv){
    require_fakes();
    static const struct newm_frontend frontend = {
        .name = "newm-test",
        .extension = "json",
        .default_config = "/nonexistent",
        .session_command = "newm-test",
        .load = load,
        .eval = eval
    };
    return newm_main(argc, argv, &frontend);
}
