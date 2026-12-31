#define _GNU_SOURCE

#include <getopt.h>
#include <glob.h>
#include <json.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "agent.h"
#include "connection.h"

#define MAX_WORDS 64

/* An entry are lines beginning with two spaces, and what is further to the right below. Its names are before the next two spaces. See print_help */
static const char usage[] =
    "Usage: newmctl [options] <query or command> [<argument> ..]\n"
    "       newmctl <query or command> --help\n"
    "\n"
    "Options:\n"
    "  -j, --json             Print JSON, even on a terminal\n"
    "  -p, --pretty           Print text, even if not on a terminal\n"
    "  -r, --raw              Print JSON in a single line\n"
    "  -q, --quiet            Print nothing but errors\n"
    "  -b, --batch            Arguments are several requests separated by ';'\n"
    "  -m, --monitor          Subscribe until interrupted instead of exiting after the first event\n"
    "  -t, --type <type>      Like swaymsg: command, subscribe, get_outputs, get_inputs, get_tree, get_workspaces, get_seats,\n"
    "                         get_bindings, get_layer_surfaces, get_version\n"
    "  -i, --instance <pid>   Process id of newm, see 'newmctl instances'\n"
    "  -s, --socket <path>    Default is $NEWMCTL_SOCKET, or else the only instance running\n"
    "  -v, --version\n"
    "  -h, --help\n"
    "\n"
    "Queries:\n"
    "  outputs                Monitors and their modes\n"
    "  windows                Windows, topmost first\n"
    "  active-window          Window with keyboard focus\n"
    "  workspaces             What is visible of each, its windows and outputs\n"
    "  layers                 Bars, backgrounds, notifications, ..\n"
    "  inputs                 Keyboards, pointers, tablets\n"
    "  seats                  Which input devices belong together\n"
    "  cursor                 Position of the pointer\n"
    "  binds                  Key bindings\n"
    "  locked                 Whether the session is locked\n"
    "  version                Of the newm running, its pid and display\n"
    "  instances              All newm running\n"
    "  get agents             Whether agents may use the desktop, see mcp\n"
    "\n"
    "Devices, windows and agents:\n"
    "  output <name> <setting> ..\n"
    "      enable | disable | power on|off|toggle | mode <width>x<height>[@<rate>] | scale <factor> |\n"
    "      position <x> <y> | transform <transform> | adaptive-sync on|off|toggle\n"
    "      <name> is one of 'newmctl outputs', the description of the monitor, or active: the one in use\n"
    "      <transform> is normal, 90, 180, 270, flipped, flipped-90, flipped-180 or flipped-270\n"
    "      Several settings are applied at once. Valid until the configuration is reloaded.\n"
    "      E.g. newmctl output eDP-1 mode 1920x1080@60 scale 1.5\n"
    "  output <name>|active click|hover|scroll|press|release <x> <y> ..\n"
    "      As for a window, but at a pixel of the screen: For whatever is to be seen there\n"
    "  keyboard type <text> | key <key>[+<key> ..] .. | focus\n"
    "      As at the real one: For whatever has the focus, and with key bindings, e.g. L-space or super+space.\n"
    "      focus tells what that is\n"
    "  window <window> focus | close | kill | fullscreen [on|off|toggle]\n"
    "      <window> is an id, active, app:<app_id> or title:<part of the title>\n"
    "  window <window> click <x> <y> [left|right|middle] [<count>] [ctrl+shift] | hover|press|release <x> <y> [<button>] |\n"
    "      drag <x> <y> <to x> <to y> | scroll <x> <y> <steps down> [<steps right>] | type <text> | key <key>[+<key> ..] ..\n"
    "      type - reads the text from the standard input, which keeps it out of the list of processes\n"
    "      Coordinates are those of the window, wherever it is\n"
    "  window <window> | output <name>|active  size | rest | capture <file> [<longest side> [<x> <y> <width> <height> [<scale>]]]\n"
    "      Size of the picture, milliseconds since the last change, and the plain pixels (BGRA). A longest side of 0 does not\n"
    "      limit it, a scale above 1 enlarges it\n"
    "  input <setting> <value>\n"
    "      layout next|prev|<index> | tap on|off | natural-scroll on|off | focus-follows-mouse on|off |\n"
    "      xkb-model | xkb-layout | xkb-variant | xkb-options <value>\n"
    "  cursor <x> <y>         Move the pointer\n"
    "  clipboard <file> | rest\n"
    "      <file>: Write the text which has been copied into this file or pipe. It has to exist, and is not emptied before\n"
    "      rest: Milliseconds since something has been copied, at most 1000000\n"
    "      E.g. f=$(mktemp); newmctl clipboard \"$f\"; sleep .1; cat \"$f\"\n"
    "  subscribe <event> ..   Wait for one of these events and print it, with --monitor all of them until interrupted\n"
    "      window, workspace, output, input, lock: Something has changed there, and what it is like now\n"
    "      agents: The user has allowed or refused agents to use the desktop. shutdown: newm ends\n"
    "      program: What has been started by spawn, which prints the pid, has ended with this status\n"
    "  screenshot <file> [<window>|output:<name>]\n"
    "      PNG of the screen or of a window, visible or not. - is the standard output\n"
    "  open <command> ..      Start a program, and print its window as soon as there is one\n"
    "  wait <text> [<seconds>]  Until there is a window whose title or app_id contains the text\n"
    "  mcp                    Server of the Model Context Protocol at standard input and output, for agents\n"
    "  mcp on|off|toggle|status  Whether agents may use it, off by default. Turning it on needs your password\n"
    "\n"
    "Where to look at. <columns> <rows> are the direction: 1 is right or down, -1 left or up\n"
    "  move <columns> <rows>              Focus the next window there, or the next block from afar\n"
    "  move_in_stack [<n>]                Focus the next of the windows on top of each other\n"
    "  move_next_view [<n>] [false]       Focus the next window. false: of all workspaces, not of this one only\n"
    "  move_workspace [<n>]               Go to the next output\n"
    "  go_to_next_block [<n>]             Focus the next block\n"
    "  focus_view <id>                    Focus this window\n"
    "  focus_mark <name>                  Focus the window with this mark\n"
    "  jump [all|tiled|floating|scratchpad] [false]\n"
    "                                     Focus a window by typing its label, by default one of those in sight. false: only this workspace\n"
    "  basic_move <columns> <rows>        Move the view without changing the focus\n"
    "  basic_scale <n>                    Zoom out by 1, or in by -1\n"
    "  toggle_overview [true]             Show all windows. true: of this workspace only\n"
    "\n"
    "The focused window\n"
    "  move_focused_view <columns> <rows>     Move the window, or its block from afar\n"
    "  resize_focused_view <columns> <rows>   Resize the window, or merge its block with the next one from afar\n"
    "  change_focused_view_workspace [<n>]    Take the window to the next output\n"
    "  toggle_focused_view_floating           Take the window off the wall, or put it back\n"
    "  toggle_fullscreen [true|false]         Fullscreen or not, by default the opposite of what it is\n"
    "  pin_focused_view left|right            Keep the window at this edge of the screen. The same once more undoes it\n"
    "  swallow_focused_view                   Show the terminal it was started from in its place\n"
    "  close_focused_view                     Close the focused window\n"
    "  close_view <id>                        Close this window\n"
    "\n"
    "Any window, by default the focused one\n"
    "  mark <name> [<id>]                 Give the window a mark. There is only one window with it\n"
    "  toggle_mark <name> [<id>]          Give the window this mark, or remove it\n"
    "  unmark <name>                      Remove this mark\n"
    "  unmark \"\" [<id>]                   Remove all marks of a window\n"
    "  move_to_scratchpad [<id>]          Hide the window until it is needed, see toggle_scratchpad\n"
    "  toggle_scratchpad [<id>]           Show the next hidden window, or this one, or hide it again\n"
    "  arrange <windows>                  Move and resize several windows at once, in tiles. What is left out does not change:\n"
    "                                     '[{\"id\": 1, \"i\": 0, \"j\": 0, \"w\": 2, \"h\": 1}, {\"id\": 2, \"tiled\": false}]'\n"
    "\n"
    "Blocks of windows, about the one of the focused window\n"
    "  group_focused_view                 Put the window into a block of its own\n"
    "  merge_focused_block <columns> <rows>  Merge the block with the next one there\n"
    "  dissolve_focused_block             Remove the block, its windows stay\n"
    "  name-block [<name>]                Name the block, or remove the name\n"
    "  color-block <color>                Color of the block, e.g. '#ff8800'\n"
    "\n"
    "Session\n"
    "  lock [anim] [dim]                  Lock the screen, with an animation or dimmed\n"
    "  ensure_locked [true|false] [true|false]  Lock the screen, with an animation (default true) and dimmed (default false)\n"
    "  unlock                             Unlock the screen, if the lock screen is broken. Only with enable_unlock_command\n"
    "  inhibit-idle | finish-inhibit-idle    Neither dim, lock nor suspend, until the second one\n"
    "  inhibit_idle [true|false]          Neither dim, lock nor suspend, until it is false\n"
    "  terminate                          End newm, and all programs in it\n"
    "\n"
    "Programs\n"
    "  spawn <command> ..                 Run it in a shell, prints the pid\n"
    "  launcher <command> ..              Run it in a shell and close the launcher\n"
    "  launch_app <command>               Like launcher, the command is a single argument\n"
    "  enter_launcher_overlay             Open the launcher\n"
    "  close-launcher                     Close the launcher\n"
    "  launcher-entries                   What the configuration has for the launcher\n"
    "  start-panel <panel> [<command>]    lock, launcher, bar, top_bar or bottom_bar: Start this one instead of that of the configuration.\n"
    "                                     Without a command the one of newm, which has a lock and a launcher\n"
    "  emit <name> [<argument>]           Send an event to the desktop shell, tells whether there is one\n"
    "\n"
    "Configuration\n"
    "  update-config                      Load the configuration again\n"
    "  config                             Print all options of the configuration in use\n"
    "  set <options>                      Change options until the configuration is loaded again: '{\"view\": {\"padding\": 20}}'\n"
    "  press_binding <keys>               Do what this key binding does, e.g. \"L-y r\". See binds\n"
    "  eval <code>                        Run code in the configuration, e.g. 'newm.views()'\n"
    "\n"
    "Information as JSON, the way the configuration gets it\n"
    "  views [<workspace>]                Windows. The first workspace is 0\n"
    "  tiles | floats | panels [<workspace>]  Windows on the wall, floating ones, or those of the desktop shell\n"
    "  dispatch workspaces | outputs      The way the configuration gets them, the queries tell something else\n"
    "  find_focused_view                  The focused window\n"
    "  current-window-title               Title of the focused window\n"
    "  get_active_workspace               Number of the one with the pointer\n"
    "  is_locked                          Whether the session is locked\n"
    "  debug                              Everything newm knows about its windows\n"
    "\n"
    "Others\n"
    "  open-virtual-output <name> | close-virtual-output <name>\n"
    "                                     An output without a monitor, e.g. to share it\n"
    "  clean                              Forget windows which are gone, if there is something left of them because of an error\n"
    "  pactl_volume <sink> <percent>      Change the volume, e.g. 0 -5\n"
    "  pactl_mute <sink>                  Mute the sink, or undo that, e.g. 0\n"
    "  dispatch <command> ..              Run a command which is named like a query\n"
    "\n"
    "Other names for the same\n"
    "  overview                           Same as toggle_overview\n"
    "  fullscreen                         Same as toggle_fullscreen, without an argument\n"
    "  focus-view <id>                    Same as focus_view\n"
    "  close-view <id>                    Same as close_view\n"
    "  name_block <name>                  Same as name-block, the name is a single argument\n"
    "  color_block <color>                Same as color-block\n"
    "  start_panel <panel> [<command>]    Same as start-panel, the command is a single argument\n"
    "  update_config                      Same as update-config\n"
    "  open_virtual_output <name>         Same as open-virtual-output\n"
    "  close_virtual_output <name>        Same as close-virtual-output\n"
    "\n"
    "Only in the configuration\n"
    "  after, cancel, every, exec, on, backlight_new, backlight_get, backlight_set, backlight_callback, wob_new, wob_display\n"
    "      They need a function or an object, see doc/actions.md. Possible by eval\n";

enum format { FORMAT_AUTO, FORMAT_PRETTY, FORMAT_JSON, FORMAT_RAW, FORMAT_QUIET };

/*
 * Pretty printing
 */
static int number(struct json_object* object, const char* key){
    return json_object_get_int(get(object, key));
}

static bool flag(struct json_object* object, const char* key){
    return json_object_get_boolean(get(object, key));
}

static size_t length(struct json_object* array){
    return json_object_is_type(array, json_type_array) ? json_object_array_length(array) : 0;
}

static void print_list(const char* label, struct json_object* array){
    if(length(array) == 0) return;
    printf("  %s: ", label);
    for(size_t i=0; i<length(array); i++) printf("%s%s", i > 0 ? ", " : "", json_object_get_string(json_object_array_get_idx(array, i)));
    printf("\n");
}

static void print_mode(struct json_object* mode){
    printf("%dx%d @ %.3f Hz", number(mode, "width"), number(mode, "height"), number(mode, "refresh") / 1000.);
}

static void print_output(struct json_object* output){
    bool active = flag(output, "active");
    printf("Output %s '%s %s %s'%s\n", text(output, "name"), text(output, "make"), text(output, "model"), text(output, "serial"),
            !active ? " (disabled)" : flag(output, "focused") ? " (focused)" : "");
    if(active){
        struct json_object* rect = get(output, "rect");
        struct json_object* features = get(output, "features");
        struct json_object* size = get(output, "physical_size");
        printf("  Current mode: ");
        print_mode(get(output, "current_mode"));
        printf("\n  Power: %s\n", flag(output, "power") ? "on" : "off");
        printf("  Position: %d,%d\n", number(rect, "x"), number(rect, "y"));
        printf("  Logical size: %dx%d\n", number(rect, "width"), number(rect, "height"));
        if(number(size, "width") > 0) printf("  Physical size: %dx%d mm\n", number(size, "width"), number(size, "height"));
        printf("  Scale factor: %f\n", json_object_get_double(get(output, "scale")));
        printf("  Subpixel hinting: %s\n", text(output, "subpixel_hinting"));
        printf("  Transform: %s\n", text(output, "transform"));
        print_list("Workspaces", get(output, "workspaces"));
        printf("  Adaptive sync: %s\n", flag(features, "adaptive_sync") ? text(output, "adaptive_sync_status") : "unsupported");
        printf("  Allow tearing: %s\n", flag(output, "allow_tearing") ? "yes" : "no");
        printf("  HDR: %s\n", flag(features, "hdr") ? "unsupported by newm, supported by the display" : "unsupported");
    }

    struct json_object* modes = get(output, "modes");
    if(length(modes) > 0) printf("  Available modes:\n");
    for(size_t i=0; i<length(modes); i++){
        struct json_object* mode = json_object_array_get_idx(modes, i);
        printf("    ");
        print_mode(mode);
        printf("%s\n", flag(mode, "preferred") ? " (preferred)" : "");
    }
    printf("\n");
}

static void print_window(struct json_object* window){
    struct json_object* rect = get(window, "rect");
    printf("Window %s '%s'%s\n", text(window, "id"), text(window, "title"), flag(window, "focused") ? " (focused)" : "");
    printf("  App: %s (%s, pid %d)\n", text(window, "app_id"), text(window, "type"), number(window, "pid"));
    printf("  Geometry: %dx%d at %d,%d\n", number(rect, "width"), number(rect, "height"), number(rect, "x"), number(rect, "y"));
    if(get(window, "workspace")) printf("  Workspace: %s\n", text(window, "workspace"));
    print_list("Outputs", get(window, "outputs"));

    static const char* const states[] = { "fullscreen", "maximized", "floating", "inhibits_idle" };
    const char* separator = "  State: ";
    for(size_t i=0; i<sizeof(states) / sizeof(states[0]); i++){
        if(!flag(window, states[i])) continue;
        printf("%s%s", separator, states[i]);
        separator = ", ";
    }
    printf("%s\n", *separator == ',' ? "\n" : "");
}

static void print_workspace(struct json_object* workspace){
    printf("Workspace %s%s\n", text(workspace, "name"), flag(workspace, "active") ? " (active)" : "");
    print_list("Outputs", get(workspace, "outputs"));
    print_list("Windows", get(workspace, "windows"));
    printf("\n");
}

static void print_input(struct json_object* input){
    printf("Input device: %s\n", text(input, "name"));
    printf("  Type: %s\n", text(input, "type"));
    printf("  Identifier: %s\n", text(input, "identifier"));
    if(get(input, "xkb_active_layout_name")) printf("  Active keyboard layout: %s\n", text(input, "xkb_active_layout_name"));
    print_list("Keyboard layouts", get(input, "xkb_layout_names"));
    struct json_object* libinput = get(input, "libinput");
    if(libinput){
        json_object_object_foreach(libinput, key, value) printf("  %s: %s\n", key, json_object_get_string(value));
    }
    printf("\n");
}

static void print_seat(struct json_object* seat){
    struct json_object* devices = get(seat, "devices");
    printf("Seat: %s\n  Capabilities: %d\n  Devices:\n", text(seat, "name"), number(seat, "capabilities"));
    for(size_t i=0; i<length(devices); i++) printf("    %s\n", text(json_object_array_get_idx(devices, i), "name"));
    printf("\n");
}

static void print_bind(struct json_object* bind){
    printf("%-24s %s\n", text(bind, "keys"), text(bind, "action"));
}

static void print_version(struct json_object* version){
    printf("newm %s (wlroots %s), pid %d on %s\n", text(version, "version"), text(version, "wlroots"), number(version, "pid"), text(version, "wayland_display"));
}

static void print_cursor(struct json_object* cursor){
    printf("%.0f,%.0f on %s\n", json_object_get_double(get(cursor, "x")), json_object_get_double(get(cursor, "y")), text(cursor, "output"));
}

static void print_lock(struct json_object* lock){
    printf("%s\n", flag(lock, "locked") ? "locked" : "unlocked");
}

static const struct {
    const char* name;
    void (*print)(struct json_object*); // For each element if the reply is an array, NULL to print JSON
} queries[] = {
    { "outputs", print_output },
    { "windows", print_window },
    { "active-window", print_window },
    { "workspaces", print_workspace },
    { "layers", print_window },
    { "inputs", print_input },
    { "seats", print_seat },
    { "cursor", print_cursor },
    { "binds", print_bind },
    { "locked", print_lock },
    { "version", print_version },
};
#define N_QUERIES (sizeof(queries) / sizeof(queries[0]))

static void print_json(struct json_object* value, enum format format){
    int flags = JSON_C_TO_STRING_NOSLASHESCAPE | (format == FORMAT_RAW ? JSON_C_TO_STRING_PLAIN : JSON_C_TO_STRING_PRETTY | JSON_C_TO_STRING_SPACED);
    puts(value ? json_object_to_json_string_ext(value, flags) : "null");
}

static void print_reply(const char* query, struct json_object* value, enum format format){
    if(format == FORMAT_QUIET) return;
    if(!query && json_object_is_type(value, json_type_string) && format == FORMAT_PRETTY){
        puts(json_object_get_string(value));
        return;
    }
    if(!query && !value) return;

    size_t i = 0;
    while(query && i < N_QUERIES && strcmp(queries[i].name, query)) i++;
    if(format != FORMAT_PRETTY || !query || i == N_QUERIES || !value){
        print_json(value, format);
    }else if(json_object_is_type(value, json_type_array)){
        for(size_t j=0; j<length(value); j++) (*queries[i].print)(json_object_array_get_idx(value, j));
    }else{
        (*queries[i].print)(value);
    }
}

static void print_event(struct json_object* event, enum format format){
    if(format == FORMAT_QUIET) return;
    if(format != FORMAT_PRETTY){
        print_json(event, format);
    }else{
        struct json_object* data = get(event, "data");
        printf("%s %s", text(event, "event"), text(event, "change"));
        if(get(data, "id")) printf(" %s", text(data, "id"));
        if(get(data, "title")) printf(" '%s'", text(data, "title"));
        else if(get(data, "xkb_active_layout_name")) printf(" '%s' %s", text(data, "name"), text(data, "xkb_active_layout_name"));
        else if(get(data, "name")) printf(" '%s'", text(data, "name"));
        else if(get(data, "locked")) printf(" %s", flag(data, "locked") ? "locked" : "unlocked");
        printf("\n");
    }
    fflush(stdout);
}

/*
 * Requests
 */
static struct json_object* make_array(size_t argc, char** argv){
    struct json_object* array = json_object_new_array();
    for(size_t i=0; i<argc; i++) json_object_array_add(array, json_object_new_string(argv[i]));
    return array;
}

static bool is_query(size_t argc, char** argv){
    /* cursor <x> <y>, lock <arg>, .. are commands */
    if(argc != 1) return false;
    for(size_t i=0; i<N_QUERIES; i++) if(!strcmp(queries[i].name, argv[0])) return true;
    return false;
}

static char* read_input(void){
    char* input = NULL;
    size_t capacity = 0;
    ssize_t length = getdelim(&input, &capacity, '\0', stdin);
    if(ferror(stdin)) die("Could not read the standard input");
    if(length > 0 && !input[length - 1]) die("The text contains a null byte");
    if(length < 0) die("There is no text at the standard input");
    return input;
}

static int request(struct connection* connection, size_t argc, char** argv, enum format format){
    const char* query = NULL;
    if(!strcmp(argv[0], "get") && argc == 2) query = argv[1];
    else if(is_query(argc, argv)) query = argv[0];

    if(query){
        send_request(connection, "query", json_object_new_string(query));
    }else{
        if(argc == 4 && !strcmp(argv[0], "window") && !strcmp(argv[2], "type") && !strcmp(argv[3], "-")) argv[3] = read_input();
        bool dispatch = !strcmp(argv[0], "dispatch") && argc > 1;
        send_request(connection, "command", make_array(argc - dispatch, argv + dispatch));
    }

    struct json_object* reply = receive_reply(connection);
    bool success = flag(reply, "success");
    if(success) print_reply(query, get(reply, "data"), format);
    else fprintf(stderr, "newmctl: %s\n", text(reply, "error"));
    json_object_put(reply);
    return success ? EXIT_SUCCESS : EXIT_FAILURE;
}

static int batch(struct connection* connection, size_t argc, char** argv, enum format format){
    char* words[MAX_WORDS];
    size_t n_words = 0;
    int status = EXIT_SUCCESS;
    for(size_t i=0; i<argc; i++){
        for(char* at=argv[i]; *at;){
            size_t blank = strspn(at, " \t\n");
            at += blank;
            size_t n = strcspn(at, " \t\n;");
            bool separator = at[n] == ';';
            char* word = at;
            at += n + (at[n] != '\0');
            word[n] = '\0';
            if(n > 0){
                if(n_words == MAX_WORDS) die("More than %d words", MAX_WORDS);
                words[n_words++] = word;
            }
            if(separator && n_words > 0){
                status |= request(connection, n_words, words, format);
                n_words = 0;
            }
        }
    }
    if(n_words > 0) status |= request(connection, n_words, words, format);
    return status;
}

static int subscribe(struct connection* connection, size_t argc, char** argv, bool monitor, enum format format){
    if(argc == 0) die("Expected the events to subscribe to");
    /* swaymsg expects '["window"]' */
    struct json_object* names = argv[0][0] == '[' ? json_tokener_parse(argv[0]) : make_array(argc, argv);
    if(!json_object_is_type(names, json_type_array)) die("Invalid list of events");
    send_request(connection, "subscribe", names);

    struct json_object* reply = receive_reply(connection);
    if(!flag(reply, "success")) die("%s", text(reply, "error"));
    json_object_put(reply);

    set_timeout(connection->fd, 0);
    struct json_object* event;
    while((event = receive(connection))){
        print_event(event, format);
        json_object_put(event);
        if(!monitor) return EXIT_SUCCESS;
    }
    return monitor ? EXIT_SUCCESS : EXIT_FAILURE;
}

static int list_instances(enum format format){
    glob_t sockets = {0};
    find_sockets(&sockets);
    struct json_object* instances = json_object_new_array();
    for(size_t i=0; i<sockets.gl_pathc; i++){
        struct connection connection = { .fd = try_connect(sockets.gl_pathv[i]) };
        if(connection.fd < 0) continue;
        send_request(&connection, "query", json_object_new_string("version"));
        struct json_object* reply = receive_reply(&connection);
        struct json_object* version = json_object_get(get(reply, "data"));
        json_object_object_add(version, "socket", json_object_new_string(sockets.gl_pathv[i]));
        json_object_array_add(instances, version);
        json_object_put(reply);
        close(connection.fd);
        free(connection.received);
    }
    globfree(&sockets);
    print_reply("version", instances, format);
    json_object_put(instances);
    return EXIT_SUCCESS;
}

/* get_outputs -> outputs */
static char* translate_type(const char* type){
    if(!strncasecmp(type, "get_", 4)) type += 4;
    if(!strcasecmp(type, "tree")) type = "windows";
    if(!strcasecmp(type, "bindings")) type = "binds";
    if(!strcasecmp(type, "layer_surfaces")) type = "layers";
    char* name = strdup(type);
    if(!name) die("Out of memory");
    for(char* at=name; *at; at++) if(*at == '_') *at = '-';
    return name;
}

/*
 * Help for a single command
 */
static bool is_named(const char* line, size_t length, const char* name){
    const char* end = memmem(line, length, "  ", 2);
    if(end) length = end - line;
    for(size_t at=0; at<length;){
        size_t n = strcspn(line + at, " ,\n");
        if(n == strlen(name) && !strncmp(line + at, name, n)) return true;
        at += n + 1;
    }
    return false;
}

static int print_help(const char* name){
    bool is_wanted = false, found = false;
    for(const char* line = strstr(usage, "\nQueries:") + 1; *line;){
        size_t length = strcspn(line, "\n");
        size_t indent = strspn(line, " ");
        if(indent <= 2) is_wanted = indent == 2 && is_named(line + 2, length - 2, name);
        if(is_wanted) printf("%.*s\n", (int)length, line);
        found |= is_wanted;
        line += length + 1;
    }
    if(!found) die("There is no command %s, see newmctl --help", name);
    return EXIT_SUCCESS;
}

int main(int argc, char** argv){
    static const struct option options[] = {
        { "json", no_argument, NULL, 'j' },
        { "pretty", no_argument, NULL, 'p' },
        { "raw", no_argument, NULL, 'r' },
        { "quiet", no_argument, NULL, 'q' },
        { "batch", no_argument, NULL, 'b' },
        { "monitor", no_argument, NULL, 'm' },
        { "type", required_argument, NULL, 't' },
        { "instance", required_argument, NULL, 'i' },
        { "socket", required_argument, NULL, 's' },
        { "version", no_argument, NULL, 'v' },
        { "help", no_argument, NULL, 'h' },
        { 0 },
    };

    enum format format = FORMAT_AUTO;
    bool is_batch = false, monitor = false;
    char *type = NULL, *path = NULL;
    int option;
    /* +: What follows the command belongs to it, e.g. negative coordinates */
    while((option = getopt_long(argc, argv, "+jprqbmt:i:s:vh", options, NULL)) != -1){
        switch(option){
        case 'j': format = FORMAT_JSON; break;
        case 'p': format = FORMAT_PRETTY; break;
        case 'r': format = FORMAT_RAW; break;
        case 'q': format = FORMAT_QUIET; break;
        case 'b': is_batch = true; break;
        case 'm': monitor = true; break;
        case 't': type = translate_type(optarg); break;
        case 'i': if(asprintf(&path, "%s/newmctl-%s.sock", get_runtime_dir(), optarg) < 0) die("Out of memory"); break;
        case 's': path = optarg; break;
        case 'v': puts("newmctl " NEWM_CORE_VERSION); return EXIT_SUCCESS;
        case 'h': fputs(usage, stdout); return EXIT_SUCCESS;
        default: return EXIT_FAILURE;
        }
    }
    if(format == FORMAT_AUTO) format = isatty(STDOUT_FILENO) ? FORMAT_PRETTY : FORMAT_JSON;

    size_t n_words = argc - optind;
    char** words = argv + optind;
    if(n_words == 2 && !type && !is_batch && (!strcmp(words[1], "-h") || !strcmp(words[1], "--help"))) return print_help(words[0]);
    bool is_subscribe = false;
    char* query[] = { "get", type };
    if(type && !strcmp(type, "subscribe")){
        is_subscribe = true;
    }else if(type && strcmp(type, "command")){
        n_words = 2;
        words = query;
    }else if(!type && n_words > 0 && !strcmp(words[0], "subscribe")){
        is_subscribe = true;
        n_words--;
        words++;
    }
    if(n_words == 0 && !is_subscribe){
        fputs(usage, stderr);
        return EXIT_FAILURE;
    }
    if(n_words == 1 && !strcmp(words[0], "instances")) return list_instances(format);

    if(n_words == 1 && !strcmp(words[0], "mcp")) return agent_serve_mcp(path);
    if(n_words == 2 && !strcmp(words[0], "mcp")) return agent_switch(path, words[1]);

    struct connection connection = open_connection(path);
    int status = is_batch || is_subscribe ? -1 : agent_run(&connection, n_words, words);
    if(status >= 0) return status;
    if(is_subscribe) return subscribe(&connection, n_words, words, monitor, format);
    if(is_batch) return batch(&connection, n_words, words, format);
    return request(&connection, n_words, words, format);
}
