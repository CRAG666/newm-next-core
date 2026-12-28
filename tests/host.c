/* The smallest possible frontend: Views next to each other, commands and queries like a real one */
#define _POSIX_C_SOURCE 200809L

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "wm/wm.h"
#include "wm/wm_config.h"
#include "wm/wm_server.h"
#include "wm/wm_view.h"

#define WIDTH 300
#define HEIGHT 200

static int n_views = 0;

static void init_view(struct wm_view* view){
    wm_content_set_box(&view->super, n_views * WIDTH, 0, WIDTH, HEIGHT);
    wm_content_set_z_index(&view->super, n_views);
    wm_content_set_opacity(&view->super, 1.);
    wm_view_request_size(view, WIDTH, HEIGHT);
    n_views++;
}

static void view_event(struct wm_view* view, const char* event){
    if(!strcmp(event, "request_activate")) wm_focus_view(view);
    if(!strcmp(event, "request_fullscreen")) wm_view_set_fullscreen(view, true);
    if(!strcmp(event, "request_nofullscreen")) wm_view_set_fullscreen(view, false);
}

static bool command(size_t argc, const char** argv, char** message){
    if(!strcmp(argv[0], "terminate")){
        wm_terminate();
        return true;
    }
    if(!strcmp(argv[0], "echo") && argc == 2){
        *message = strdup(argv[1]);
        return true;
    }
    *message = strdup("Unknown command");
    return false;
}

static char* query(const char* name){
    if(strcmp(name, "workspaces")) return NULL;
    return strdup("[{\"name\": \"1\", \"outputs\": [\"HEADLESS-1\"], \"windows\": [1, 2, 3, 4], \"active\": true}]");
}

int main(void){
    struct wm_config config;
    wm_config_init_default(&config);
    config.enable_xwayland = false;

    get_wm()->callback_init_view = init_view;
    get_wm()->callback_view_event = view_event;
    get_wm()->callback_command = command;
    get_wm()->callback_query = query;

    wm_init(&config);
    int status = wm_run();
    wm_destroy();
    wm_config_destroy(&config);
    return status;
}
