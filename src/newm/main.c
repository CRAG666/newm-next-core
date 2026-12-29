#include <errno.h>
#include <getopt.h>
#include <json.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/eventfd.h>
#include <sys/stat.h>
#include <unistd.h>
#include <wlr/types/wlr_keyboard.h>
#include <wlr/util/log.h>

#include "wm/wm.h"
#include "wm/wm_config.h"
#include "wm/wm_view.h"

#include "layout.h"

static struct newm_layout layout;

static void handle_layout_change(struct wm_layout* outputs){ newm_layout_change(&layout, outputs); }
static void handle_ready(void){ newm_layout_ready(&layout); }
static void handle_update(void){ newm_layout_update(&layout); }
static void handle_init_view(struct wm_view* view){ newm_view_create(&layout, view); }

/* wm_view::data is the newm_view */
static void handle_destroy_view(struct wm_view* view){ if(view->data) newm_view_destroy(view->data); }
static void handle_view_event(struct wm_view* view, const char* event){
    if(view->data) newm_view_event(view->data, event);
    if(layout.ipc) newm_ipc_changed(layout.ipc);
}

static void handle_update_view(struct wm_view* wm_view){
    if(!wm_view->data) return;
    layout.now = newm_now();
    newm_view_update(wm_view->data);
    struct newm_widget* widget;
    wl_list_for_each(widget, &layout.widgets, link) newm_widget_update(widget);
}

static bool handle_key(struct wlr_keyboard_key_event* event, const char* keysyms){
    newm_layout_activity(&layout);
    return newm_layout_key(&layout, event->state == WL_KEYBOARD_KEY_STATE_PRESSED, keysyms);
}

static bool handle_modifiers(struct wlr_keyboard_modifiers* modifiers){
    newm_layout_activity(&layout);
    newm_layout_modifiers(&layout, modifiers->depressed);
    return false;
}

static bool handle_motion(double dx, double dy, double x, double y, uint32_t time_msec){
    newm_layout_activity(&layout);
    return newm_layout_motion(&layout, dx, dy, x, y);
}

static bool handle_button(struct wlr_pointer_button_event* event){
    newm_layout_activity(&layout);
    return newm_layout_button(&layout);
}

static bool handle_axis(struct wlr_pointer_axis_event* event){
    newm_layout_activity(&layout);
    return newm_layout_axis(&layout, event->orientation == WL_POINTER_AXIS_HORIZONTAL_SCROLL, event->delta);
}

static bool handle_swipe_begin(struct wlr_pointer_swipe_begin_event* event){
    newm_layout_activity(&layout);
    return !newm_layout_is_locked(&layout) && newm_gestures_swipe_begin(&layout, event->fingers);
}

static bool handle_swipe_update(struct wlr_pointer_swipe_update_event* event){
    newm_layout_activity(&layout);
    return newm_gestures_swipe_update(&layout, event->dx, event->dy);
}

static bool handle_swipe_end(struct wlr_pointer_swipe_end_event* event){
    newm_layout_activity(&layout);
    return newm_gestures_swipe_end(&layout);
}

static void handle_lid(bool closed){
    newm_script_tell(&layout, "lid", newm_bool(closed));
}

static void handle_session_lock(bool locked){
    newm_layout_session_lock(&layout, locked);
}

/* Commands and spawn have a single argument, which are all of the words */
static bool handle_command(size_t argc, const char** argv, char** message){
    if(newm_has_action(argv[0]) && strcmp(argv[0], "spawn")) return newm_layout_run_action(argv[0], argc - 1, argv + 1, message);

    size_t size = 1;
    for(size_t i=1; i<argc; i++) size += strlen(argv[i]) + 1;
    char* argument = calloc(size, 1), *end = argument;
    if(!argument) abort();
    for(size_t i=1; i<argc; i++){
        if(i > 1) *end++ = ' ';
        end = stpcpy(end, argv[i]);
    }
    bool success = newm_layout_command(&layout, argv[0], argument, message);
    free(argument);
    return success;
}

static char* handle_query(const char* name){
    struct json_object* json = NULL;
    if(!strcmp(name, "workspaces")) json = newm_layout_describe_workspaces(&layout);
    if(!strcmp(name, "binds")) json = newm_keys_describe(&layout.keys);
    if(!strcmp(name, "agents")){
        json = json_object_new_object();
        json_object_object_add(json, "allowed", json_object_new_boolean(layout.auth && newm_auth_allows_agents(layout.auth)));
    }
    char* text = json ? strdup(json_object_to_json_string(json)) : NULL;
    json_object_put(json);
    return text;
}

static void handle_describe_view(struct wm_view* wm_view, struct json_object* description){
    const struct newm_view* view = wm_view->data;
    if(!view || newm_view_is_layer(view)) return;
    struct newm_value* values = newm_view_describe(view);
    static const char* const keys[] = { "marks", "hidden", "scratchpad", "pinned", "block", "block_name", "i", "j", "w", "h" };
    for(size_t i=0; i<sizeof(keys) / sizeof(keys[0]); i++) json_object_object_add(description, keys[i], newm_to_json(newm_get(values, keys[i])));
    newm_unref(values);
}

static void set_callbacks(void){
    struct wm* wm = get_wm();
    wm->callback_layout_change = handle_layout_change;
    wm->callback_key = handle_key;
    wm->callback_modifiers = handle_modifiers;
    wm->callback_motion = handle_motion;
    wm->callback_button = handle_button;
    wm->callback_axis = handle_axis;
    wm->callback_gesture_swipe_begin = handle_swipe_begin;
    wm->callback_gesture_swipe_update = handle_swipe_update;
    wm->callback_gesture_swipe_end = handle_swipe_end;
    wm->callback_init_view = handle_init_view;
    wm->callback_destroy_view = handle_destroy_view;
    wm->callback_view_event = handle_view_event;
    wm->callback_ready = handle_ready;
    wm->callback_session_lock = handle_session_lock;
    wm->callback_lid = handle_lid;
    wm->callback_update_view = handle_update_view;
    wm->callback_update = handle_update;
    wm->callback_command = handle_command;
    wm->callback_query = handle_query;
    wm->callback_describe_view = handle_describe_view;
}

static void clear_callbacks(void){
    struct wm_server* server = get_wm()->server;
    *get_wm() = (struct wm){ .server = server };
}

/*
 * Neither blocked nor ignored, like wl_event_loop_add_signal would: This is inherited by whatever is started, also by the
 * configuration itself. Handlers are not.
 */
static int stop_requested = -1; // eventfd
static pid_t main_process;

static void handle_signal(int signal){
    if(getpid() != main_process) _exit(128 + signal); // Forked, but nothing executed yet
    int previous = errno;
    eventfd_write(stop_requested, 1);
    errno = previous;
}

static void handle_broken_pipe(int signal){}

static int handle_stop(int fd, uint32_t mask, void* data){
    wm_terminate();
    return 0;
}

static void set_signal_handlers(void){
    main_process = getpid();
    stop_requested = eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
    if(stop_requested < 0) abort();
    struct sigaction action = { .sa_handler = handle_signal, .sa_flags = SA_RESTART };
    sigaction(SIGINT, &action, NULL);
    sigaction(SIGTERM, &action, NULL);
    action.sa_handler = handle_broken_pipe;
    sigaction(SIGPIPE, &action, NULL);
}

/* On a terminal of its own nobody reads it, and it would shine through. Keeps the one of the last time */
static void redirect_output(void){
    const char* home = getenv("HOME");
    char* directory, *path, *previous;
    if(asprintf(&directory, "%s/.cache", home ? home : "/tmp") < 0) abort();
    mkdir(directory, 0755);
    free(directory);
    if(asprintf(&directory, "%s/.cache/newm", home ? home : "/tmp") < 0) abort();
    mkdir(directory, 0755);
    if(asprintf(&path, "%s/newm_log", directory) < 0 || asprintf(&previous, "%s.old", path) < 0) abort();
    rename(path, previous);
    printf("Logging to %s\n", path);
    fflush(stdout);
    if(!freopen(path, "w", stderr)) perror(path);
    else dup2(STDERR_FILENO, STDOUT_FILENO);
    free(previous);
    free(path);
    free(directory);
}

static void print_usage(const char* program, const struct newm_frontend* frontend){
    printf("Usage: %s [options]\n\n"
        "  -c, --config <file>  Instead of ~/.config/newm/config.%s\n"
        "  -d, --debug          Verbose output\n"
        "  -v, --version\n"
        "  -h, --help\n\n"
        "Use newmctl to control it while running.\n", program, frontend->extension);
}

int newm_main(int argc, char** argv, const struct newm_frontend* frontend){
    static const struct option options[] = {
        { "config", required_argument, NULL, 'c' },
        { "debug", no_argument, NULL, 'd' },
        { "version", no_argument, NULL, 'v' },
        { "help", no_argument, NULL, 'h' },
        { 0 }
    };
    layout.frontend = frontend;
    int option;
    while((option = getopt_long(argc, argv, "c:dvh", options, NULL)) != -1){
        switch(option){
        case 'c': layout.config_path = optarg; break;
        case 'd': layout.debug = true; break;
        case 'v':
            printf("%s %s\n", frontend->name, NEWM_CORE_VERSION);
            return 0;
        case 'h':
            print_usage(argv[0], frontend);
            return 0;
        default:
            print_usage(argv[0], frontend);
            return 1;
        }
    }

    bool nested = getenv("WAYLAND_DISPLAY") || getenv("DISPLAY");
    if(!nested && isatty(STDERR_FILENO)) redirect_output();
    if(!nested) setenv("XDG_SESSION_DESKTOP", "newm", true);
    if(!nested) setenv("XDG_CURRENT_DESKTOP", "newm", false);
    wlr_log_init(layout.debug ? WLR_DEBUG : WLR_INFO, NULL);

    set_signal_handlers();

    newm = &layout;
    char* error = NULL;
    newm_layout_load_config(&layout, true, &error);
    free(error);

    wm_config_init_default(&layout.core_config);
    newm_config_apply_core(&layout.core_config, layout.debug);
    wm_init(&layout.core_config);
    newm_layout_init(&layout);
    set_callbacks();
    struct wl_event_source* stop = wl_event_loop_add_fd(layout.loop, stop_requested, WL_EVENT_READABLE, handle_stop, NULL);
    int status = wm_run();
    wl_event_source_remove(stop);

    clear_callbacks();
    newm_layout_finish(&layout);
    wm_destroy();
    newm_config_apply(NULL);
    wm_config_destroy(&layout.core_config);
    newm = NULL;
    return status;
}
