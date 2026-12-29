#define _POSIX_C_SOURCE 200809L

#include <errno.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <wlr/util/log.h>

#include "wm/wm_background_effect.h"
#include "wm/wm_config.h"
#include "wm/wm_server.h"
#include "wm/wm_layout.h"
#include "wm/wm_seat.h"
#include "wm/wm_renderer.h"

static void xcursor_setenv(struct wm_config* config){
    char cursor_size_fmt[16];
    snprintf(cursor_size_fmt, sizeof(cursor_size_fmt), "%u", config->xcursor_size);
    setenv("XCURSOR_SIZE", cursor_size_fmt, 1);
    if (config->xcursor_theme != NULL) {
        setenv("XCURSOR_THEME", config->xcursor_theme, 1);
    }
}

void wm_config_init_default(struct wm_config *config) {
    config->enable_xwayland = true;

    config->callback_frequency = 10;

    strcpy(config->xkb_model, "");
    strcpy(config->xkb_layout, "");
    strcpy(config->xkb_variant, "");
    strcpy(config->xkb_options, "");
    config->repeat_rate = 25;
    config->repeat_delay = 600;
    strcpy(config->texture_shaders, "basic");

    wl_list_init(&config->outputs);

    const char *cursor_theme = getenv("XCURSOR_THEME");
    unsigned cursor_size = 24;
    const char *env_cursor_size = getenv("XCURSOR_SIZE");
    if (env_cursor_size && strlen(env_cursor_size) > 0) {
        errno = 0;
        char *end;
        unsigned size = strtoul(env_cursor_size, &end, 10);
        if (!*end && errno == 0) {
            cursor_size = size;
        }
    }

    config->xcursor_theme = strdup(cursor_theme ? cursor_theme : "");
    config->xcursor_size = cursor_size;

    config->natural_scroll = true;
    config->tap_to_click = true;
    config->mouse = config->touchpad = (struct wm_config_pointer){ .flat_accel = -1, .accel_speed = NAN, .natural_scroll = -1, .tap_to_click = -1, .middle_emulation = -1, .disable_while_typing = -1 };
    config->hide_cursor_while_typing = false;

    config->focus_follows_mouse = true;
    config->focus_on_enter_only = false;
    config->resize_blend_time = 0.15;
    config->blur_radius = 5;
    config->blur_passes = 3;
    config->constrain_popups_to_toplevel = false;

    config->encourage_csd = true;
    config->debug = false;
}

void wm_config_reset_default(struct wm_config* config){
    struct wm_config_output *output, *tmp;
    wl_list_for_each_safe(output, tmp, &config->outputs, link) {
        wl_list_remove(&output->link);
        free(output);
    }
    free(config->xcursor_theme);
    wm_config_init_default(config);
}

void wm_config_reconfigure(struct wm_config* config, struct wm_server* server){
    wm_seat_reconfigure(server->wm_seat);
    wm_layout_reconfigure(server->wm_layout);
    wm_server_reconfigure(server);

    xcursor_setenv(config);
    wm_renderer_select_texture_shaders(server->wm_renderer, config->texture_shaders);
    wm_renderer_ensure_mode(server->wm_renderer, wm_config_get_renderer_mode(config));
    wm_background_effects_reconfigure(server->wm_background_effects);
}

enum wm_renderer_mode wm_config_get_renderer_mode(struct wm_config* config){
    if(!strcmp(config->renderer_mode, "wlr")){
        return WM_RENDERER_WLR;
    }else if(!strcmp(config->renderer_mode, "newm")){
        return WM_RENDERER_CUSTOM;
    } 

    return WM_RENDERER_CUSTOM;
}

void wm_config_set_xcursor_theme(struct wm_config* config, const char* xcursor_theme){
    free(config->xcursor_theme);
    config->xcursor_theme = strdup(xcursor_theme);
    xcursor_setenv(config);
}

void wm_config_set_xcursor_size(struct wm_config* config, int xcursor_size){
    config->xcursor_size = xcursor_size;
    xcursor_setenv(config);
}

void wm_config_describe_output(char description[static WM_OUTPUT_STRLEN], const struct wlr_output* output){
    snprintf(description, WM_OUTPUT_STRLEN, "%s %s %s", output->make ? output->make : "Unknown",
            output->model ? output->model : "Unknown", output->serial ? output->serial : "Unknown");
}

bool wm_config_names_output(const char* name, const char* connector, const char* description){
    return !strcmp(name, "*") || !strcmp(name, connector) || !strcmp(name, description);
}

struct wm_config_output* wm_config_add_output(struct wm_config* config, const struct wm_config_output* output){
    struct wm_config_output* new = calloc(1, sizeof(struct wm_config_output));
    if(!new) abort();
    *new = *output;
    wl_list_insert(&config->outputs, &new->link);
    return new;
}

struct wm_config_output* wm_config_find_output(struct wm_config* config, const char* connector, const char* description){
    struct wm_config_output* output;
    wl_list_for_each(output, &config->outputs, link) if(wm_config_names_output(output->name, connector, description)) return output;
    return NULL;
}

struct wm_config_output* wm_config_own_output(struct wm_config* config, const struct wlr_output* output){
    char description[WM_OUTPUT_STRLEN];
    wm_config_describe_output(description, output);
    struct wm_config_output* found = wm_config_find_output(config, output->name, description);
    if(found && !strcmp(found->name, output->name)) return found;

    struct wm_config_output own = { 0 };
    if(found) own = *found;
    snprintf(own.name, sizeof(own.name), "%s", output->name);
    return wm_config_add_output(config, &own);
}

bool wm_config_parse_mode(const char* text, struct wm_config_output* output){
    int width, height, end = 0;
    if(sscanf(text, "%dx%d%n", &width, &height, &end) != 2 || width <= 0 || height <= 0) return false;

    double refresh = 0.;
    if(text[end] == '@'){
        char* suffix;
        refresh = strtod(text + end + 1, &suffix);
        if(suffix == text + end + 1 || !(refresh > 0. && refresh < 10000.) || (*suffix && strcasecmp(suffix, "Hz"))) return false;
    }else if(text[end]) return false;

    output->width = width;
    output->height = height;
    output->mHz = round(refresh * 1000.);
    return true;
}

void wm_config_destroy(struct wm_config *config) {
    struct wm_config_output *output, *tmp;
    wl_list_for_each_safe(output, tmp, &config->outputs, link) {
        wl_list_remove(&output->link);
        free(output);
    }
    free(config->xcursor_theme);
    config->xcursor_theme = NULL;
}
