#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <json.h>
#include <wlr/util/log.h>

#include "wm/wm_config.h"

#include "config.h"
#include "minmax.h"

struct newm_config conf;

struct newm_value* newm_config_lookup(const char* path){
    struct newm_value* value = conf.source;
    while(value && *path){
        char key[64];
        size_t n = strcspn(path, ".");
        if(n >= sizeof(key)) return NULL;
        memcpy(key, path, n);
        key[n] = 0;
        value = newm_get(value, key);
        path += n + (path[n] == '.');
    }
    return value;
}

static void check(const char* path, const struct newm_value* value, enum newm_type expected){
    if(value && newm_type(value) != expected && !(expected == NEWM_BOOL && newm_type(value) == NEWM_NUMBER)){
        wlr_log(WLR_ERROR, "Config: %s is not of the expected type, using the default", path);
    }
}

void newm_config_apply(struct newm_value* source){
    struct newm_value* previous = conf.source;
    conf.source = source;

    struct newm_value* value;
#define NUMBER(member, path, fallback) \
    value = newm_config_lookup(path); check(path, value, NEWM_NUMBER); conf.member = newm_to_number(value, fallback);
#define BOOL(member, path, fallback) \
    value = newm_config_lookup(path); check(path, value, NEWM_BOOL); conf.member = newm_to_bool(value, fallback);
#define TRISTATE(member, path) \
    value = newm_config_lookup(path); conf.member = value ? newm_to_bool(value, false) : -1;
#define STRING(member, path, fallback) \
    value = newm_config_lookup(path); check(path, value, NEWM_STRING); conf.member = newm_to_string(value, fallback);
#define OPTIONAL(member, path, fallback) \
    value = newm_config_lookup(path); \
    if(newm_type(value) == NEWM_BOOL && !value->boolean){ \
        conf.member = NULL; \
    }else{ \
        check(path, value, NEWM_STRING); \
        conf.member = newm_to_string(value, fallback); \
    }
#define VALUE(member, path) conf.member = newm_config_lookup(path);
    NEWM_CONFIG_KEYS(NUMBER, BOOL, TRISTATE, STRING, OPTIONAL, VALUE)
#undef NUMBER
#undef BOOL
#undef TRISTATE
#undef STRING
#undef OPTIONAL
#undef VALUE

    newm_unref(previous);
}

static void describe(FILE* out, const char* path){
    const struct newm_value* value = newm_config_lookup(path);
    if(newm_type(value) == NEWM_NIL){
        fprintf(out, "%-45s (default)\n", path);
    }else if(newm_type(value) == NEWM_FUNCTION){
        fprintf(out, "%-45s <function>\n", path);
    }else{
        struct json_object* json = newm_to_json(value);
        fprintf(out, "%-45s %s\n", path, json_object_to_json_string_ext(json, JSON_C_TO_STRING_PLAIN | JSON_C_TO_STRING_NOSLASHESCAPE));
        json_object_put(json);
    }
}

char* newm_config_describe(void){
    char* text = NULL;
    size_t size;
    FILE* out = open_memstream(&text, &size);
    if(!out) return NULL;
#define KEY(member, path, ...) describe(out, path);
    NEWM_CONFIG_KEYS(KEY, KEY, KEY, KEY, KEY, KEY)
#undef KEY
    fclose(out);
    return text;
}

static bool parse_color(const char* text, struct newm_color* color){
    unsigned r, g, b, a = 255;
    int n = 0;
    if(sscanf(text, "#%2x%2x%2x%n", &r, &g, &b, &n) != 3 || n != 7) return false;
    if(text[7] && sscanf(text + 7, "%2x", &a) != 1) return false;
    *color = (struct newm_color){ r / 255.f, g / 255.f, b / 255.f, a / 255.f };
    return true;
}

struct newm_color newm_color(const struct newm_value* value, const char* fallback){
    struct newm_color color = { 1., 1., 1., 1. };
    if(!value){
        parse_color(fallback, &color);
    }else if(newm_type(value) == NEWM_STRING){
        if(!parse_color(value->string, &color)) wlr_log(WLR_ERROR, "Config: Could not parse color '%s'", value->string);
    }else if(newm_length(value) >= 3){
        color = (struct newm_color){
            min(newm_to_number(newm_at(value, 0), 1.), 1.), min(newm_to_number(newm_at(value, 1), 1.), 1.),
            min(newm_to_number(newm_at(value, 2), 1.), 1.), min(newm_to_number(newm_at(value, 3), 1.), 1.)
        };
    }
    return color;
}

static void copy_string(char target[static WM_CONFIG_STRLEN], const char* key){
    const char* value = newm_to_string(newm_get(conf.core, key), NULL);
    if(!value) return;
    if(strlen(value) < WM_CONFIG_STRLEN) strcpy(target, value);
    else wlr_log(WLR_ERROR, "Config: '%s' is too long", key);
}

const struct newm_value* newm_config_output(const char* connector, const char* description){
    for(size_t i=newm_length(conf.outputs); i-- > 0;){
        const struct newm_value* output = newm_at(conf.outputs, i);
        if(wm_config_names_output(newm_to_string(newm_get(output, "name"), ""), connector, description)) return output;
    }
    return NULL;
}

static void add_output(struct wm_config* config, const struct newm_value* value){
#define NUMBER(key, fallback) newm_to_number(newm_get(value, key), fallback)
    struct wm_config_output output = { .scale = NUMBER("scale", 0.), .width = NUMBER("width", 0.), .height = NUMBER("height", 0.), .mHz = NUMBER("mHz", 0.),
        .pos_x = NUMBER("pos_x", WM_CONFIG_POS_MIN - 1.), .pos_y = NUMBER("pos_y", WM_CONFIG_POS_MIN - 1.), .transform = NUMBER("transform", 0.),
        .disabled = !newm_to_bool(newm_get(value, "enabled"), true), .adaptive_sync = newm_to_bool(newm_get(value, "adaptive_sync"), false),
        .low_latency = newm_to_bool(newm_get(value, "low_latency"), false), .supersample = NUMBER("supersample", 1.) };
#undef NUMBER
    snprintf(output.name, sizeof(output.name), "%s", newm_to_string(newm_get(value, "name"), ""));
    snprintf(output.icc, sizeof(output.icc), "%s", newm_to_string(newm_get(value, "icc"), ""));
    const char* mode = newm_to_string(newm_get(value, "mode"), NULL);
    if(mode && !wm_config_parse_mode(mode, &output)) wlr_log(WLR_ERROR, "Config: Expected a mode like 1920x1080@60Hz instead of '%s'", mode);
    wm_config_add_output(config, &output);
}

static void set_pointer(struct wm_config_pointer* pointer, const char* key){
    const struct newm_value* table = newm_get(conf.core, key), *value;
#define SWITCH(name) pointer->name = (value = newm_get(table, #name)) ? newm_to_bool(value, false) : -1;
    SWITCH(natural_scroll)
    SWITCH(tap_to_click)
    SWITCH(middle_emulation)
    SWITCH(disable_while_typing)
#undef SWITCH
    pointer->accel_speed = newm_to_number(newm_get(table, "accel_speed"), NAN);
    const char* profile = newm_to_string(newm_get(table, "accel_profile"), NULL);
    pointer->flat_accel = profile ? !strcmp(profile, "flat") : -1;
    if(profile && strcmp(profile, "flat") && strcmp(profile, "adaptive")) wlr_log(WLR_ERROR, "Config: Expected 'flat' or 'adaptive' for wm.%s.accel_profile", key);
}

void newm_config_apply_core(struct wm_config* config, bool debug){
    for(size_t i=0; i<newm_length(conf.outputs); i++) add_output(config, newm_at(conf.outputs, i));

    copy_string(config->xkb_model, "xkb_model");
    copy_string(config->xkb_layout, "xkb_layout");
    copy_string(config->xkb_variant, "xkb_variant");
    copy_string(config->xkb_options, "xkb_options");
    copy_string(config->texture_shaders, "texture_shaders");
    copy_string(config->renderer_mode, "renderer_mode");

    const struct newm_value* value;
    if((value = newm_get(conf.core, "xcursor_theme")) && newm_type(value) == NEWM_STRING) wm_config_set_xcursor_theme(config, value->string);
    if((value = newm_get(conf.core, "xcursor_size"))) wm_config_set_xcursor_size(config, newm_to_number(value, 24.));

#define BOOL(key) config->key = newm_to_bool(newm_get(conf.core, #key), config->key);
    BOOL(enable_xwayland)
    BOOL(focus_follows_mouse)
    BOOL(focus_on_enter_only)
    BOOL(constrain_popups_to_toplevel)
    BOOL(encourage_csd)
    BOOL(tap_to_click)
    BOOL(natural_scroll)
    BOOL(hide_cursor_while_typing)
    BOOL(debug)
#undef BOOL
    set_pointer(&config->mouse, "mouse");
    set_pointer(&config->touchpad, "touchpad");
    config->debug |= debug;
    config->repeat_rate = max(0., newm_to_number(newm_get(conf.core, "repeat_rate"), config->repeat_rate));
    config->repeat_delay = max(0., newm_to_number(newm_get(conf.core, "repeat_delay"), config->repeat_delay));
    config->resize_blend_time = newm_to_number(newm_get(conf.core, "resize_blend_time"), config->resize_blend_time);
    value = newm_get(conf.core, "blur");
    config->blur_radius = max(0., newm_to_number(newm_get(value, "radius"), config->blur_radius));
    config->blur_passes = max(0., newm_to_number(newm_get(value, "passes"), config->blur_passes));
}
