#define _GNU_SOURCE

#include <json.h>
#include <regex.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "wm/wm_ipc.h"
#include "wm/wm_ipc_sway.h"

#define MAX_WORDS 64
#define EVENT_BIT 0x80000000u

/* Below 2^53 because of JavaScript, and far away from wm_view::id */
#define ROOT_ID (1ll << 40)
#define OUTPUT_ID (1ll << 41)
#define WORKSPACE_ID (1ll << 42)

enum request {
    RUN_COMMAND, GET_WORKSPACES, SUBSCRIBE, GET_OUTPUTS, GET_TREE, GET_MARKS, GET_BAR_CONFIG, GET_VERSION, GET_BINDING_MODES,
    GET_CONFIG, SEND_TICK, SYNC, GET_BINDING_STATE, GET_INPUTS = 100, GET_SEATS
};

static struct json_object* get(struct json_object* object, const char* key){
    return json_object_object_get(object, key);
}

static const char* get_string(struct json_object* object, const char* key){
    const char* string = json_object_get_string(get(object, key));
    return string ? string : "";
}

static void copy(struct json_object* target, const char* key, struct json_object* value){
    json_object_object_add(target, key, json_object_get(value));
}

static void add_int(struct json_object* object, const char* key, int64_t value){
    json_object_object_add(object, key, json_object_new_int64(value));
}

static void add_bool(struct json_object* object, const char* key, bool value){
    json_object_object_add(object, key, json_object_new_boolean(value));
}

static void add_string(struct json_object* object, const char* key, const char* value){
    json_object_object_add(object, key, value ? json_object_new_string(value) : NULL);
}

static struct json_object* query(struct wm_server* server, const char* name){
    char* error = NULL;
    struct json_object* reply = wm_ipc_query(server, name, &error);
    free(error);
    return reply;
}

/*
 * Tree
 */
static struct json_object* new_node(int64_t id, const char* type, struct json_object* name, struct json_object* rect, const char* layout){
    struct json_object* node = json_object_new_object();
    add_int(node, "id", id);
    add_string(node, "type", type);
    copy(node, "name", name);
    if(rect) copy(node, "rect", rect);
    add_string(node, "layout", layout);
    add_string(node, "orientation", "none");
    add_string(node, "border", "none");
    add_int(node, "current_border_width", 0);
    add_bool(node, "focused", false);
    add_bool(node, "urgent", false);
    add_bool(node, "sticky", false);
    json_object_object_add(node, "marks", json_object_new_array());
    json_object_object_add(node, "focus", json_object_new_array());
    json_object_object_add(node, "nodes", json_object_new_array());
    json_object_object_add(node, "floating_nodes", json_object_new_array());
    return node;
}

/* Takes over child. What has the focus is the first one of the list */
static void add_child(struct json_object* parent, const char* list, struct json_object* child, bool focused){
    struct json_object* order = get(parent, "focus");
    if(focused) json_object_array_insert_idx(order, 0, json_object_get(get(child, "id")));
    else json_object_array_add(order, json_object_get(get(child, "id")));
    json_object_array_add(get(parent, list), child);
}

static struct json_object* describe_window(struct json_object* window){
    bool x11 = !strcmp(get_string(window, "type"), "xwayland");
    bool floating = json_object_get_boolean(get(window, "floating"));
    struct json_object* node = new_node(json_object_get_int64(get(window, "id")), floating ? "floating_con" : "con", get(window, "title"), get(window, "rect"), "none");
    copy(node, "geometry", get(window, "rect"));
    copy(node, "window_rect", get(window, "rect"));
    copy(node, "pid", get(window, "pid"));
    copy(node, "focused", get(window, "active"));
    copy(node, "foreign_toplevel_identifier", get(window, "foreign_toplevel_identifier"));
    copy(node, "inhibit_idle", get(window, "inhibits_idle"));
    add_int(node, "fullscreen_mode", json_object_get_boolean(get(window, "fullscreen")));
    add_bool(node, "visible", json_object_array_length(get(window, "outputs")) > 0);
    add_string(node, "shell", x11 ? "xwayland" : "xdg_shell");
    if(get(window, "marks")) copy(node, "marks", get(window, "marks"));
    add_string(node, "scratchpad_state", json_object_get_boolean(get(window, "scratchpad")) ? "changed" : "none");
    copy(node, "app_id", x11 ? NULL : get(window, "app_id"));
    if(x11){
        struct json_object* properties = json_object_new_object();
        copy(properties, "class", get(window, "app_id"));
        copy(properties, "instance", get(window, "app_id"));
        copy(properties, "title", get(window, "title"));
        json_object_object_add(node, "window_properties", properties);
        copy(node, "window", get(window, "id"));
    }
    return node;
}

static struct json_object* find_by_name(struct json_object* list, const char* name){
    for(size_t i=0; i<json_object_array_length(list); i++){
        struct json_object* item = json_object_array_get_idx(list, i);
        if(!strcmp(get_string(item, "name"), name)) return item;
    }
    return NULL;
}

/* A part of the wall is on several outputs if they are next to each other, but clients expect a single one: The focused */
static const char* get_output(struct json_object* workspace, struct json_object* outputs){
    struct json_object* names = get(workspace, "outputs");
    const char* first = NULL;
    for(size_t i=0; i<json_object_array_length(names); i++){
        const char* name = json_object_get_string(json_object_array_get_idx(names, i));
        if(json_object_get_boolean(get(find_by_name(outputs, name), "focused"))) return name;
        if(!first) first = name;
    }
    return first;
}

static struct json_object* describe_workspace(struct json_object* workspace, struct json_object* outputs, size_t index){
    const char* output = get_output(workspace, outputs);
    struct json_object* node = new_node(WORKSPACE_ID + index, "workspace", get(workspace, "name"), output ? get(find_by_name(outputs, output), "rect") : NULL, "splith");
    char* end;
    const char* name = get_string(workspace, "name");
    long number = strtol(name, &end, 10);
    add_int(node, "num", end != name ? number : -1);
    add_string(node, "output", output);
    add_bool(node, "visible", output);
    copy(node, "focused", get(workspace, "active"));
    return node;
}

static struct json_object* get_workspaces(struct wm_server* server){
    struct json_object* workspaces = query(server, "workspaces"), *outputs = query(server, "outputs"), *nodes = json_object_new_array();
    for(size_t i=0; i<(workspaces ? json_object_array_length(workspaces) : 0); i++){
        struct json_object* node = describe_workspace(json_object_array_get_idx(workspaces, i), outputs, i);
        if(get(node, "output")) json_object_array_add(nodes, node);
        else json_object_put(node);
    }
    json_object_put(workspaces);
    json_object_put(outputs);
    return nodes;
}

static struct json_object* get_outputs(struct wm_server* server){
    struct json_object* outputs = query(server, "outputs");
    for(size_t i=0; i<json_object_array_length(outputs); i++){
        struct json_object* output = json_object_array_get_idx(outputs, i);
        struct json_object* names = get(output, "workspaces");
        add_int(output, "id", OUTPUT_ID + i);
        add_string(output, "type", "output");
        copy(output, "dpms", get(output, "power"));
        copy(output, "current_workspace", json_object_array_length(names) ? json_object_array_get_idx(names, 0) : NULL);
    }
    return outputs;
}

static struct json_object* get_tree(struct wm_server* server){
    struct json_object* outputs = get_outputs(server), *workspaces = get_workspaces(server), *windows = query(server, "windows");
    struct json_object* name = json_object_new_string("root");
    struct json_object* root = new_node(ROOT_ID, "root", name, NULL, "splith");
    json_object_put(name);
    /* Borrowed, by name */
    struct json_object* output_nodes = json_object_new_object(), *workspace_nodes = json_object_new_object();

    for(size_t i=0; i<json_object_array_length(outputs); i++){
        struct json_object* output = json_object_array_get_idx(outputs, i);
        struct json_object* node = new_node(OUTPUT_ID + i, "output", get(output, "name"), get(output, "rect"), "output");
        json_object_object_foreach(output, key, value) if(!get(node, key)) copy(node, key, value);
        copy(output_nodes, get_string(output, "name"), node);
        add_child(root, "nodes", node, json_object_get_boolean(get(output, "focused")));
    }
    for(size_t i=0; i<json_object_array_length(workspaces); i++){
        struct json_object* node = json_object_get(json_object_array_get_idx(workspaces, i));
        copy(workspace_nodes, get_string(node, "name"), node);
        struct json_object* parent = get(output_nodes, get_string(node, "output"));
        if(parent) add_child(parent, "nodes", node, json_object_get_boolean(get(node, "focused")));
        else json_object_put(node);
    }
    for(size_t i=0; i<json_object_array_length(windows); i++){
        struct json_object* window = json_object_array_get_idx(windows, i);
        struct json_object* parent = get(workspace_nodes, get_string(window, "workspace"));
        if(!parent) continue;
        bool focused = json_object_get_boolean(get(window, "active"));
        add_child(parent, json_object_get_boolean(get(window, "floating")) ? "floating_nodes" : "nodes", describe_window(window), focused);
        if(focused) add_bool(parent, "focused", false); // Only the innermost one
    }
    json_object_put(output_nodes);
    json_object_put(workspace_nodes);
    json_object_put(windows);
    json_object_put(workspaces);
    json_object_put(outputs);
    return root;
}

static struct json_object* get_marks(struct wm_server* server){
    struct json_object* windows = query(server, "windows"), *names = json_object_new_array();
    for(size_t i=0; i<json_object_array_length(windows); i++){
        struct json_object* marks = get(json_object_array_get_idx(windows, i), "marks");
        for(size_t j=0; j<(marks ? json_object_array_length(marks) : 0); j++) json_object_array_add(names, json_object_get(json_object_array_get_idx(marks, j)));
    }
    json_object_put(windows);
    return names;
}

/*
 * Commands
 */

/* Splits text in place, which ends at any of the separators outside of quotes. Returns what follows, or NULL */
static char* split(char* text, const char* separators, const char** words, size_t* n, char* separator){
    char* at = text;
    *n = 0;
    *separator = 0;
    while(true){
        at += strspn(at, " \t\n");
        if(!*at) return NULL;
        if(strchr(separators, *at)){
            *separator = *at;
            return at + 1;
        }
        char* word = at, *end = at, quote = 0;
        for(; *at && (quote || !strchr(" \t\n", *at)); at++){
            if(!quote && strchr(separators, *at)) break;
            if(*at == '\\' && quote && at[1]) *end++ = *++at;
            else if(quote ? *at == quote : (*at == '"' || *at == '\'')) quote = quote ? 0 : *at;
            else *end++ = *at;
        }
        char last = *at;
        *end = 0;
        if(*n < MAX_WORDS) words[(*n)++] = word;
        if(!last) return NULL;
        at++;
        if(strchr(separators, last)){
            *separator = last;
            return at;
        }
    }
}

static bool matches_text(const char* pattern, const char* text){
    regex_t regex;
    if(regcomp(&regex, pattern, REG_EXTENDED | REG_NOSUB)) return false;
    bool matched = !regexec(&regex, text, 0, NULL, 0);
    regfree(&regex);
    return matched;
}

static bool matches_any(const char* pattern, struct json_object* texts){
    for(size_t i=0; i<(texts ? json_object_array_length(texts) : 0); i++){
        if(matches_text(pattern, json_object_get_string(json_object_array_get_idx(texts, i)))) return true;
    }
    return false;
}

/* criteria: con_id=5, app_id=^foot$, .. */
static bool matches(struct json_object* window, const char** criteria, size_t n){
    bool x11 = !strcmp(get_string(window, "type"), "xwayland");
    for(size_t i=0; i<n; i++){
        const char* value = strchr(criteria[i], '=');
        size_t length = value ? (size_t)(value - criteria[i]) : 0;
        if(!value) return false;
        value++;
#define IS(name) (length == strlen(name) && !strncmp(criteria[i], name, length))
        bool matched;
        if(IS("con_id")) matched = !strcmp(value, "__focused__") ? json_object_get_boolean(get(window, "active")) : !strcmp(value, get_string(window, "id"));
        else if(IS("pid")) matched = !strcmp(value, get_string(window, "pid"));
        else if(IS("app_id")) matched = !x11 && matches_text(value, get_string(window, "app_id"));
        else if(IS("class") || IS("instance")) matched = x11 && matches_text(value, get_string(window, "app_id"));
        else if(IS("con_mark")) matched = matches_any(value, get(window, "marks"));
        else if(IS("title")) matched = matches_text(value, get_string(window, "title"));
        else matched = false;
#undef IS
        if(!matched) return false;
    }
    return n > 0;
}

static bool run(struct wm_server* server, char** message, size_t argc, const char** argv){
    free(*message);
    *message = NULL;
    return wm_ipc_run(server, argc, argv, message);
}
#define RUN(...) run(server, message, sizeof((const char*[]){ __VA_ARGS__ }) / sizeof(const char*), (const char*[]){ __VA_ARGS__ })

/* mark [--add|--replace] [--toggle] <name> */
static bool run_mark(struct wm_server* server, const char* window, const char** words, size_t n, char** message){
    bool add = false, toggle = false;
    size_t at = 1;
    for(; at < n && !strncmp(words[at], "--", 2); at++){
        add |= !strcmp(words[at], "--add");
        toggle |= !strcmp(words[at], "--toggle");
    }
    if(at + 1 != n){
        *message = strdup("Expected a single name");
        return false;
    }
    if(!add && !toggle && !RUN("unmark", "", window)) return false;
    return RUN(toggle ? "toggle_mark" : "mark", words[at], window);
}

static bool is_scratchpad(const char** words, size_t n, const char* command){
    return n > 1 && !strcmp(words[0], command) && !strcmp(words[n - 1], !strcmp(command, "move") ? "scratchpad" : "show");
}

static bool is_for_windows(const char** words, size_t n){
    static const char* const commands[] = { "focus", "kill", "fullscreen", "mark", "unmark" };
    for(size_t i=0; i<sizeof(commands) / sizeof(commands[0]); i++) if(!strcmp(words[0], commands[i])) return true;
    return is_scratchpad(words, n, "move") || is_scratchpad(words, n, "scratchpad");
}

static bool run_for_window(struct wm_server* server, const char* window, const char** words, size_t n, char** message){
    if(!strcmp(words[0], "mark")) return run_mark(server, window, words, n, message);
    if(!strcmp(words[0], "unmark")) return RUN("unmark", n > 1 ? words[1] : "", window);
    if(!strcmp(words[0], "move")) return RUN("move_to_scratchpad", window);
    if(!strcmp(words[0], "scratchpad")) return RUN("toggle_scratchpad", window);
    if(!strcmp(words[0], "focus")) return RUN("window", window, "focus");
    if(!strcmp(words[0], "kill")) return RUN("window", window, "close");
    const char* mode = n > 1 ? words[1] : "toggle";
    return RUN("window", window, "fullscreen", !strcmp(mode, "enable") ? "on" : !strcmp(mode, "disable") ? "off" : mode);
}

static bool run_for_windows(struct wm_server* server, const char** criteria, size_t n_criteria, const char** words, size_t n, char** message){
    struct json_object* windows = query(server, "windows");
    bool success = true, found = false;
    for(size_t i=0; i<json_object_array_length(windows) && success; i++){
        struct json_object* window = json_object_array_get_idx(windows, i);
        if(!matches(window, criteria, n_criteria)) continue;
        found = true;
        success = run_for_window(server, get_string(window, "id"), words, n, message);
    }
    json_object_put(windows);
    if(!found) *message = strdup("No matching node.");
    return found && success;
}

static bool run_for_outputs(struct wm_server* server, const char** words, size_t n, char** message){
    if(n < 2 || strcmp(words[1], "*")) return run(server, message, n, words);
    struct json_object* outputs = query(server, "outputs");
    bool success = true;
    for(size_t i=0; i<json_object_array_length(outputs) && success; i++){
        words[1] = get_string(json_object_array_get_idx(outputs, i), "name");
        success = run(server, message, n, words);
    }
    json_object_put(outputs);
    return success;
}

/* The one with the keyboard, or which had it before a launcher */
static struct json_object* get_active_window(struct wm_server* server){
    struct json_object* windows = query(server, "windows"), *active = NULL;
    for(size_t i=0; i<json_object_array_length(windows) && !active; i++){
        struct json_object* window = json_object_array_get_idx(windows, i);
        if(json_object_get_boolean(get(window, "active"))) active = json_object_get(window);
    }
    json_object_put(windows);
    return active;
}

/* floating toggle|enable|disable */
static bool run_floating(struct wm_server* server, const char* mode, char** message){
    struct json_object* window = get_active_window(server);
    bool found = window, floating = json_object_get_boolean(get(window, "floating"));
    json_object_put(window);
    if(!found){
        *message = strdup("There is no focused window");
        return false;
    }
    if(!strcmp(mode, floating ? "enable" : "disable")) return true;
    if(strcmp(mode, "toggle") && strcmp(mode, "enable") && strcmp(mode, "disable")){
        *message = strdup("Expected toggle, enable or disable");
        return false;
    }
    return RUN("toggle_focused_view_floating");
}

/* How far output is away from the other one towards direction, 0 if it is not there */
static int64_t find_distance(struct json_object* output, struct json_object* from, const char* direction){
    struct json_object* a = get(from, "rect"), *b = get(output, "rect");
#define CENTER(rect, at, size) (2 * json_object_get_int64(get(rect, at)) + json_object_get_int64(get(rect, size)))
    int64_t x = CENTER(b, "x", "width") - CENTER(a, "x", "width"), y = CENTER(b, "y", "height") - CENTER(a, "y", "height");
#undef CENTER
    int64_t towards = !strcmp(direction, "left") ? -x : !strcmp(direction, "right") ? x : !strcmp(direction, "up") ? -y : y;
    return towards > 0 ? llabs(x) + llabs(y) : 0;
}

/* target: The name of an output, or left, right, up, down */
static bool move_to_output(struct wm_server* server, const char* target, char** message){
    static const char* const directions[] = { "left", "right", "up", "down" };
    bool is_direction = false;
    for(size_t i=0; i<sizeof(directions) / sizeof(directions[0]); i++) is_direction |= !strcmp(target, directions[i]);

    struct json_object* window = get_active_window(server), *workspaces = query(server, "workspaces"), *outputs = query(server, "outputs");
    size_t n = workspaces ? json_object_array_length(workspaces) : 0, from = n, to = n;
    for(size_t i=0; i<n; i++) if(!strcmp(get_string(json_object_array_get_idx(workspaces, i), "name"), get_string(window, "workspace"))) from = i;
    int64_t best = INT64_MAX;
    for(size_t i=0; i<n && from < n; i++){
        const char* name = get_output(json_object_array_get_idx(workspaces, i), outputs);
        if(!name) continue;
        if(!is_direction){
            struct json_object* names = get(json_object_array_get_idx(workspaces, i), "outputs");
            for(size_t j=0; j<json_object_array_length(names); j++) if(!strcmp(json_object_get_string(json_object_array_get_idx(names, j)), target)) to = i;
            continue;
        }
        const char* current = get_output(json_object_array_get_idx(workspaces, from), outputs);
        int64_t distance = current ? find_distance(find_by_name(outputs, name), find_by_name(outputs, current), target) : 0;
        if(!distance || distance >= best) continue;
        best = distance;
        to = i;
    }
    bool tiled = window && !json_object_get_boolean(get(window, "floating"));
    json_object_put(window);
    json_object_put(workspaces);
    json_object_put(outputs);

    if(!tiled || to == n){
        *message = strdup(tiled ? "There is no such output" : "There is no focused window on the wall");
        return false;
    }
    if(from == to) return true;
    char delta[16];
    snprintf(delta, sizeof(delta), "%d", (int)to - (int)from);
    return RUN("change_focused_view_workspace", delta);
}

/* move [container|window] [to] output <target> */
static const char* get_target_output(const char** words, size_t n){
    size_t at = 1;
    if(at < n && (!strcmp(words[at], "container") || !strcmp(words[at], "window"))) at++;
    if(at < n && !strcmp(words[at], "to")) at++;
    return at + 2 == n && !strcmp(words[at], "output") ? words[at + 1] : NULL;
}

static bool run_words(struct wm_server* server, const char** criteria, size_t n_criteria, const char** words, size_t n, char** message){
    if(n_criteria && is_for_windows(words, n)) return run_for_windows(server, criteria, n_criteria, words, n, message);
    bool alone = !strcmp(words[0], "focus") || !strcmp(words[0], "kill");
    if(!strcmp(words[0], "mark") || !strcmp(words[0], "fullscreen") || is_scratchpad(words, n, "move") || (alone && n == 1)){
        return run_for_windows(server, (const char*[]){ "con_id=__focused__" }, 1, words, n, message);
    }
    if(is_scratchpad(words, n, "scratchpad")) return RUN("toggle_scratchpad");
    if(n == 1 && !strcmp(words[0], "unmark")) return run_for_windows(server, (const char*[]){ "title=" }, 1, words, n, message);
    if(!n_criteria && !strcmp(words[0], "floating")) return run_floating(server, n > 1 ? words[1] : "", message);
    const char* output = !n_criteria && !strcmp(words[0], "move") ? get_target_output(words, n) : NULL;
    if(output) return move_to_output(server, output, message);
    if(n == 2 && !strcmp(words[0], "pin")) return RUN("pin_focused_view", !strcmp(words[1], "end") ? "right" : "left");
    if(!strcmp(words[0], "output")) return run_for_outputs(server, words, n, message);
    if(!strcmp(words[0], "exit")) return RUN("terminate");
    if(!strcmp(words[0], "reload")) return RUN("update-config");
    if(n == 4 && !strcmp(words[0], "input") && !strcmp(words[2], "xkb_switch_layout")) return RUN("input", "layout", words[3]);
    return run(server, message, n, words);
}

static bool starts_with(const char* text, const char* word){
    size_t length = strlen(word);
    return !strncmp(text, word, length) && (text[length] == ' ' || text[length] == '\t');
}

static struct json_object* run_commands(struct wm_server* server, const char* payload){
    struct json_object* replies = json_object_new_array();
    char* text = strdup(payload), *at = text, separator;
    const char* criteria[MAX_WORDS], *words[MAX_WORDS];
    size_t n_criteria = 0, n;
    while(at){
        at += strspn(at, " \t\n;,");
        if(!*at) break;
        if(*at == '['){
            at = split(at + 1, "]", criteria, &n_criteria, &separator);
            continue;
        }

        char* message = NULL;
        bool success;
        if(starts_with(at, "exec") || starts_with(at, "exec_always")){
            /* It is up to the shell */
            at += strcspn(at, " \t");
            at += strspn(at, " \t");
            if(starts_with(at, "--no-startup-id")) at += strlen("--no-startup-id") + 1;
            success = run(server, &message, 2, (const char*[]){ "spawn", at });
            at = NULL;
        }else{
            at = split(at, ";,", words, &n, &separator);
            success = n && run_words(server, criteria, n_criteria, words, n, &message);
            if(separator == ';') n_criteria = 0;
        }

        struct json_object* reply = json_object_new_object();
        add_bool(reply, "success", success);
        if(!success) add_string(reply, "error", message ? message : "Failed");
        json_object_array_add(replies, reply);
        free(message);
    }
    free(text);
    return replies;
}

/*
 * Requests
 */
static struct json_object* new_success(bool success){
    struct json_object* reply = json_object_new_object();
    add_bool(reply, "success", success);
    return reply;
}

static struct json_object* subscribe(const char* payload, uint32_t* subscribed){
    /* These never happen */
    static const char* const ignored[] = { "mode", "barconfig_update", "bar_state_update", "binding", "tick" };
    struct json_object* names = json_tokener_parse(payload);
    bool success = json_object_is_type(names, json_type_array);
    uint32_t wanted = 0;
    for(size_t i=0; success && i<json_object_array_length(names); i++){
        const char* name = json_object_get_string(json_object_array_get_idx(names, i));
        int event = name ? wm_ipc_find_event(name) : -1;
        bool known = event >= 0;
        for(size_t j=0; name && j<sizeof(ignored) / sizeof(ignored[0]); j++) known |= !strcmp(ignored[j], name);
        if(event >= 0) wanted |= 1u << event;
        success = known;
    }
    json_object_put(names);
    if(success) *subscribed |= wanted;
    return new_success(success);
}

static struct json_object* get_version(void){
    int major = 0, minor = 0, patch = 0;
    sscanf(NEWM_CORE_VERSION, "%d.%d.%d", &major, &minor, &patch);
    struct json_object* version = json_object_new_object();
    add_int(version, "major", major);
    add_int(version, "minor", minor);
    add_int(version, "patch", patch);
    add_string(version, "human_readable", "newm " NEWM_CORE_VERSION);
    add_string(version, "variant", "newm");
    add_string(version, "loaded_config_file_name", "");
    return version;
}

struct json_object* wm_ipc_sway_request(struct wm_server* server, uint32_t type, const char* payload, uint32_t* subscribed){
    struct json_object* reply;
    switch(type){
    case RUN_COMMAND: return run_commands(server, payload);
    case GET_WORKSPACES: return get_workspaces(server);
    case SUBSCRIBE: return subscribe(payload, subscribed);
    case GET_OUTPUTS: return get_outputs(server);
    case GET_TREE: return get_tree(server);
    case GET_MARKS: return get_marks(server);
    case GET_BAR_CONFIG: return json_object_new_array();
    case GET_VERSION: return get_version();
    case GET_BINDING_MODES:
        reply = json_object_new_array();
        json_object_array_add(reply, json_object_new_string("default"));
        return reply;
    case GET_CONFIG:
        reply = json_object_new_object();
        add_string(reply, "config", "");
        return reply;
    case GET_BINDING_STATE:
        reply = json_object_new_object();
        add_string(reply, "name", "default");
        return reply;
    case GET_INPUTS: return query(server, "inputs");
    case GET_SEATS: return query(server, "seats");
    default: return new_success(false);
    }
}

/*
 * Events
 */
static struct json_object* new_event(const char* change){
    struct json_object* event = json_object_new_object();
    add_string(event, "change", change);
    return event;
}

void wm_ipc_sway_event(struct wm_server* server, const char* name, const char* change, struct json_object* data, wm_ipc_sway_send_t send, void* target){
    static const struct { const char* name; uint32_t type; } types[] = {
        { "workspace", 0 }, { "output", 1 }, { "window", 3 }, { "shutdown", 6 }, { "input", 21 }
    };
    size_t index = 0, n_types = sizeof(types) / sizeof(types[0]);
    while(index < n_types && strcmp(types[index].name, name)) index++;
    if(index == n_types) return;
    uint32_t type = EVENT_BIT | types[index].type;

    struct json_object* event;
    if(!strcmp(name, "workspace")){
        /* Any of them could have changed, so all are to be read again after telling which one it is now */
        struct json_object* workspaces = get_workspaces(server);
        event = new_event("focus");
        json_object_object_add(event, "old", NULL);
        json_object_object_add(event, "current", NULL);
        for(size_t i=0; i<json_object_array_length(workspaces); i++){
            struct json_object* workspace = json_object_array_get_idx(workspaces, i);
            if(json_object_get_boolean(get(workspace, "focused"))) copy(event, "current", workspace);
        }
        if(get(event, "current")) send(target, type, event);
        json_object_put(event);
        json_object_put(workspaces);
        event = new_event("reload");
        json_object_object_add(event, "old", NULL);
        json_object_object_add(event, "current", NULL);
    }else if(!strcmp(name, "window")){
        event = new_event(!strcmp(change, "fullscreen") ? "fullscreen_mode" : change);
        json_object_object_add(event, "container", describe_window(data));
    }else if(!strcmp(name, "output")){
        event = new_event("unspecified");
    }else{
        event = new_event(change);
        if(!strcmp(name, "input")) copy(event, "input", data);
    }
    send(target, type, event);
    json_object_put(event);
}
