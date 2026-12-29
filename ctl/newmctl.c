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

static const char usage[] =
    "Usage: newmctl [options] <query or command> [<argument> ..]\n"
    "\n"
    "Options:\n"
    "  -j, --json             Print JSON, even on a terminal\n"
    "  -p, --pretty           Print text, even if not on a terminal\n"
    "  -r, --raw              Print JSON in a single line\n"
    "  -q, --quiet            Print nothing but errors\n"
    "  -b, --batch            Arguments are several requests separated by ';'\n"
    "  -m, --monitor          Subscribe until interrupted instead of exiting after the first event\n"
    "  -t, --type <type>      Like swaymsg: command, subscribe, get_outputs, get_inputs, ..\n"
    "  -i, --instance <pid>   Process id of newm, see 'newmctl instances'\n"
    "  -s, --socket <path>    Default is $NEWMCTL_SOCKET, or else the only instance running\n"
    "  -v, --version\n"
    "  -h, --help\n"
    "\n"
    "Queries:\n"
    "  outputs                Monitors and their modes\n"
    "  windows                Windows, topmost first\n"
    "  active-window          Window with keyboard focus\n"
    "  workspaces\n"
    "  layers                 Bars, backgrounds, notifications, ..\n"
    "  inputs                 Keyboards, pointers, tablets\n"
    "  seats\n"
    "  cursor                 Position of the pointer\n"
    "  binds                  Key bindings\n"
    "  locked                 Whether the session is locked\n"
    "  version\n"
    "  instances              All newm running\n"
    "  get <name>             Any other one, e.g. provided by the frontend\n"
    "\n"
    "Commands:\n"
    "  output <name> <setting> ..\n"
    "      enable | disable | power on|off|toggle | mode <width>x<height>[@<rate>] | scale <factor> |\n"
    "      position <x> <y> | transform <transform> | adaptive-sync on|off|toggle\n"
    "      Several settings are applied at once. Valid until the configuration is reloaded.\n"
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
    "  window <window> | output <name>|active  size | rest | capture <file> [<longest side> [<x> <y> <width> <height>]]\n"
    "      Size of the picture, milliseconds since the last change, and the plain pixels (BGRA)\n"
    "  input <setting> <value>\n"
    "      layout next|prev|<index> | tap on|off | natural-scroll on|off | focus-follows-mouse on|off |\n"
    "      xkb-model | xkb-layout | xkb-variant | xkb-options <value>\n"
    "  cursor <x> <y>         Move the pointer\n"
    "  subscribe <event> ..   window, workspace, output, input, lock, program, shutdown\n"
    "      program: What has been started by spawn, which prints the pid, has ended with this status\n"
    "  screenshot <file> [<window>|output:<name>]\n"
    "      PNG of the screen or of a window, visible or not. - is the standard output\n"
    "  open <command> ..      Start a program, and print its window as soon as there is one\n"
    "  wait <text> [<seconds>]  Until there is a window whose title or app_id contains the text\n"
    "  mcp                    Server of the Model Context Protocol at standard input and output, for agents\n"
    "  mcp on|off|toggle|status  Whether agents may use it, off by default. Turning it on needs your password\n"
    "  eval <code>            Run code in the configuration, e.g. 'newm.views()'\n"
    "  dispatch <command> ..  Skip the queries, for commands of the frontend named like one\n"
    "  Everything else is up to the frontend, e.g. lock, update-config, overview, terminate\n";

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
