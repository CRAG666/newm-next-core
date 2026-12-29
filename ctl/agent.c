#define _GNU_SOURCE

#include <cairo.h>
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include "agent.h"
#include "connection.h"

#define PICTURE_SIDE 1568 // Larger ones are scaled down by models on their own, coordinates would not match any more
#define SETTLE_INTERVAL 120 // ms
#define SETTLE_LIMIT 1500 // ms, for what never stops moving
#define POLL_INTERVAL 100 // ms
#define WAIT_SECONDS 15
#define MAX_WAIT_SECONDS 120
#define REACTION_SECONDS 1. // Until a window has the focus, or is gone
#define DRAG_STEPS 12
#define DRAG_INTERVAL 15 // ms
#define MAX_WORDS 32
#define MAX_PRESSES 16

static void sleep_msec(int msec){
    nanosleep(&(struct timespec){ .tv_sec = msec / 1000, .tv_nsec = msec % 1000 * 1000000L }, NULL);
}

static double now_seconds(void){
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    return now.tv_sec + now.tv_nsec / 1e9;
}

/*
 * Whether agents may use the desktop, for all of them until logging out. There is a file as long as they may
 */
static char* get_switch_path(void){
    char* path;
    if(asprintf(&path, "%s/newmctl-mcp", get_runtime_dir()) < 0) die("Out of memory");
    return path;
}

static bool is_switched_on(void){
    char* path = get_switch_path();
    bool on = !access(path, F_OK);
    free(path);
    return on;
}

static bool switch_to(bool on){
    char* path = get_switch_path();
    int fd = on ? open(path, O_WRONLY | O_CREAT | O_CLOEXEC, 0600) : -1;
    bool success = on ? fd >= 0 : !unlink(path) || errno == ENOENT;
    if(fd >= 0) close(fd);
    free(path);
    return success;
}

int agent_switch(const char* word){
    bool status = !strcmp(word, "status"), toggle = !strcmp(word, "toggle"), on = !strcmp(word, "on");
    if(!status && !toggle && !on && strcmp(word, "off")) die("Expected on, off, toggle or status");
    if(!status && !switch_to(toggle ? !is_switched_on() : on)) die("Could not switch it: %m");
    puts(is_switched_on() ? "on" : "off");
    return EXIT_SUCCESS;
}

/*
 * Requests. The error is owned by the caller
 */
static bool ask(struct connection* connection, const char* kind, struct json_object* request, struct json_object** answer, char** error){
    send_request(connection, kind, request);
    struct json_object* reply = receive(connection);
    bool success = reply && json_object_get_boolean(get(reply, "success"));
    if(!success) *error = strdup(reply ? text(reply, "error") : "newm does not answer");
    if(answer) *answer = success ? json_object_get(get(reply, "data")) : NULL;
    json_object_put(reply);
    return success;
}

static bool command(struct connection* connection, size_t n_words, const char* const* words, struct json_object** answer, char** error){
    struct json_object* array = json_object_new_array();
    for(size_t i=0; i<n_words; i++) json_object_array_add(array, json_object_new_string(words[i]));
    return ask(connection, "command", array, answer, error);
}
#define COMMAND(connection, error, ...) command(connection, sizeof((const char*[]){ __VA_ARGS__ }) / sizeof(char*), (const char*[]){ __VA_ARGS__ }, NULL, error)

static struct json_object* query(struct connection* connection, const char* name, char** error){
    struct json_object* answer = NULL;
    ask(connection, "query", json_object_new_string(name), &answer, error);
    return answer;
}

/*
 * Pictures
 */
static cairo_surface_t* read_picture(const char* path, const char* size, char** error){
    int width, height;
    if(sscanf(size, "%dx%d", &width, &height) != 2) width = height = 0;
    cairo_surface_t* picture = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, width, height);
    FILE* file = fopen(path, "re");
    size_t n = (size_t)cairo_image_surface_get_stride(picture) * height;
    bool success = file && n > 0 && fread(cairo_image_surface_get_data(picture), 1, n, file) == n;
    if(file) fclose(file);
    if(success){
        cairo_surface_mark_dirty(picture);
        return picture;
    }
    cairo_surface_destroy(picture);
    *error = strdup("Could not read the picture");
    return NULL;
}

static bool same_picture(cairo_surface_t* a, cairo_surface_t* b){
    int stride = cairo_image_surface_get_stride(a), height = cairo_image_surface_get_height(a);
    return stride == cairo_image_surface_get_stride(b) && height == cairo_image_surface_get_height(b) &&
        !memcmp(cairo_image_surface_get_data(a), cairo_image_surface_get_data(b), (size_t)stride * height);
}

/* kind: window or output. Waits for the end of animations, and for windows out of sight to draw again */
static cairo_surface_t* take_picture(struct connection* connection, const char* kind, const char* name, int longest, char** error){
    char *path, side[16];
    if(asprintf(&path, "%s/newm-picture-XXXXXX", get_runtime_dir()) < 0) die("Out of memory");
    int fd = mkostemp(path, O_CLOEXEC);
    if(fd < 0){
        *error = strdup("Could not create a file in $XDG_RUNTIME_DIR");
        free(path);
        return NULL;
    }
    close(fd);
    snprintf(side, sizeof(side), "%d", longest);

    cairo_surface_t* picture = NULL;
    bool settled = false;
    for(double end=now_seconds() + SETTLE_LIMIT / 1000.; !settled;){
        const char* words[] = { kind, name, "capture", path, side };
        struct json_object* size;
        cairo_surface_t* next = NULL;
        if(command(connection, longest ? 5 : 4, words, &size, error)) next = read_picture(path, json_object_get_string(size), error);
        json_object_put(size);
        settled = !next || (picture && same_picture(picture, next)) || now_seconds() > end;
        cairo_surface_destroy(picture);
        picture = next;
        if(!settled) sleep_msec(SETTLE_INTERVAL);
    }
    unlink(path);
    free(path);
    return picture;
}

/* Name of the one with the pointer */
static char* find_output(struct connection* connection, char** error){
    struct json_object* outputs = query(connection, "outputs", error);
    if(!outputs) return NULL;
    char* name = NULL;
    for(size_t i=0; i<json_object_array_length(outputs); i++){
        struct json_object* output = json_object_array_get_idx(outputs, i);
        if(!json_object_get_boolean(get(output, "active"))) continue;
        bool focused = json_object_get_boolean(get(output, "focused"));
        if(name && !focused) continue;
        free(name);
        name = strdup(text(output, "name"));
    }
    json_object_put(outputs);
    if(!name) *error = strdup("There is no output");
    return name;
}

static cairo_surface_t* take_screen(struct connection* connection, int longest, char** error){
    char* output = find_output(connection, error);
    cairo_surface_t* picture = output ? take_picture(connection, "output", output, longest, error) : NULL;
    free(output);
    return picture;
}

static cairo_status_t write_file(void* file, const unsigned char* bytes, unsigned n){
    return fwrite(bytes, 1, n, file) == n ? CAIRO_STATUS_SUCCESS : CAIRO_STATUS_WRITE_ERROR;
}

/*
 * Windows
 */
static struct json_object* find_window(struct json_object* windows, int64_t id){
    for(size_t i=0; i<json_object_array_length(windows); i++){
        struct json_object* window = json_object_array_get_idx(windows, i);
        if(json_object_get_int64(get(window, "id")) == id) return window;
    }
    return NULL;
}

static bool contains(struct json_object* window, const char* key, const char* part){
    const char* value = json_object_get_string(get(window, key));
    return value && strcasestr(value, part);
}

/* One which has not been among known (if given), and contains part (if given). NULL without error if there is none in time */
static struct json_object* wait_for_window(struct connection* connection, struct json_object* known, const char* part, double seconds, char** error){
    double end = now_seconds() + seconds;
    while(true){
        struct json_object* windows = query(connection, "windows", error);
        if(!windows) return NULL;
        for(size_t i=0; i<json_object_array_length(windows); i++){
            struct json_object* window = json_object_array_get_idx(windows, i);
            if(known && find_window(known, json_object_get_int64(get(window, "id")))) continue;
            if(part && !contains(window, "title", part) && !contains(window, "app_id", part)) continue;
            json_object_get(window);
            json_object_put(windows);
            return window;
        }
        json_object_put(windows);
        if(now_seconds() > end) return NULL;
        sleep_msec(POLL_INTERVAL);
    }
}

static struct json_object* open_program(struct connection* connection, const char* program, double seconds, char** error){
    struct json_object* known = query(connection, "windows", error);
    struct json_object* window = NULL;
    if(known && COMMAND(connection, error, "spawn", program)) window = wait_for_window(connection, known, NULL, seconds, error);
    json_object_put(known);
    return window;
}

/* Slowly, as programs decide by distance and time whether it is a drag */
static bool drag(struct connection* connection, const char* window, const double from[2], const double to[2], char** error){
    char x[32], y[32];
    for(int i=0; i<=DRAG_STEPS; i++){
        snprintf(x, sizeof(x), "%.2f", from[0] + (to[0] - from[0]) * i / DRAG_STEPS);
        snprintf(y, sizeof(y), "%.2f", from[1] + (to[1] - from[1]) * i / DRAG_STEPS);
        if(!COMMAND(connection, error, "window", window, i ? "hover" : "press", x, y)){
            char* ignored = NULL;
            if(i) COMMAND(connection, &ignored, "window", window, "release", x, y);
            free(ignored);
            return false;
        }
        sleep_msec(DRAG_INTERVAL);
    }
    return COMMAND(connection, error, "window", window, "release", x, y);
}

/*
 * Command line
 */
static double parse_number(const char* word){
    char* end;
    double number = strtod(word, &end);
    if(end == word || *end || !isfinite(number)) die("Expected a number instead of '%s'", word);
    return number;
}

static char* join(size_t n, char** words){
    char* joined;
    size_t size;
    FILE* stream = open_memstream(&joined, &size);
    if(!stream) die("Out of memory");
    for(size_t i=0; i<n; i++) fprintf(stream, "%s%s", i ? " " : "", words[i]);
    fclose(stream);
    return joined;
}

static void screenshot(struct connection* connection, const char* path, const char* target){
    char* error = NULL;
    cairo_surface_t* picture = !target ? take_screen(connection, 0, &error) :
        !strncmp(target, "output:", 7) ? take_picture(connection, "output", target + 7, 0, &error) :
        take_picture(connection, "window", target, 0, &error);
    if(!picture) die("%s", error);
    FILE* file = !strcmp(path, "-") ? stdout : fopen(path, "we");
    if(!file) die("Could not open %s: %m", path);
    cairo_status_t status = cairo_surface_write_to_png_stream(picture, write_file, file);
    if(fclose(file) || status) die("Could not write %s", path);
    cairo_surface_destroy(picture);
}

int agent_run(struct connection* connection, size_t argc, char** argv){
    char* error = NULL;
    struct json_object* window = NULL;
    if(!strcmp(argv[0], "screenshot")){
        if(argc < 2 || argc > 3) die("Expected screenshot <file> [<window>|output:<name>]");
        screenshot(connection, argv[1], argc > 2 ? argv[2] : NULL);
        return EXIT_SUCCESS;
    }else if(!strcmp(argv[0], "window") && argc == 7 && !strcmp(argv[2], "drag")){
        double from[] = { parse_number(argv[3]), parse_number(argv[4]) }, to[] = { parse_number(argv[5]), parse_number(argv[6]) };
        if(!drag(connection, argv[1], from, to, &error)) die("%s", error);
        return EXIT_SUCCESS;
    }else if(!strcmp(argv[0], "open") && argc > 1){
        char* program = join(argc - 1, argv + 1);
        window = open_program(connection, program, WAIT_SECONDS, &error);
        free(program);
    }else if(!strcmp(argv[0], "wait") && (argc == 2 || argc == 3)){
        window = wait_for_window(connection, NULL, argv[1], argc > 2 ? parse_number(argv[2]) : WAIT_SECONDS, &error);
    }else return -1;

    if(!window) die("%s", error ? error : "There is no such window yet");
    puts(json_object_to_json_string_ext(window, JSON_C_TO_STRING_PRETTY | JSON_C_TO_STRING_SPACED | JSON_C_TO_STRING_NOSLASHESCAPE));
    json_object_put(window);
    return EXIT_SUCCESS;
}

/*
 * Model Context Protocol, https://modelcontextprotocol.io/specification
 */
#define MODERN_VERSION "2026-07-28" // Stateless, every request tells its version
static const char* const legacy_versions[] = { "2025-11-25", "2025-06-18", "2025-03-26", "2024-11-05" }; // With initialize
#define N_LEGACY_VERSIONS (sizeof(legacy_versions) / sizeof(legacy_versions[0]))

enum { PARSE_ERROR = -32700, INVALID_REQUEST = -32600, UNKNOWN_METHOD = -32601, INVALID_PARAMS = -32602, UNSUPPORTED_VERSION = -32022 };

static const char instructions[] =
    "newm is the Wayland compositor of this desktop: Windows are tiles on an endless wall, the screen shows a part of it. "
    "It is off by default: Turn it on with 'power' once the task needs the desktop, and off again as soon as you are done with it. "
    "Start with 'windows' to see what is open, or 'open' to start a program. 'screenshot' of a window works even if it is not visible, "
    "and its pixels are the coordinates for click, drag, scroll and hover. Prefer the keyboard where it is quicker, e.g. ctrl+l and typing "
    "an address in a browser. Move and resize several windows at once with 'arrange'. "
    "Shortcuts of the desktop, e.g. super+space, are run by 'action' with press_binding, 'key' is for those of programs. "
    "Pass screenshot: true to see the result of an action right away. The desktop belongs to a person who may be using it at the same time: Leave windows alone which are not part of the task, and do not close what you have not opened.";

struct call {
    struct connection* connection;
    struct json_object* arguments;
    struct json_object* content;
    char* error;
    char window[24]; // As given
    double scale; // Of its pictures
};

static struct json_object* parse_constant(const char* json){
    struct json_object* value = json_tokener_parse(json);
    if(!value) die("Invalid constant %s", json);
    return value;
}

static void add_text(struct call* call, const char* value){
    struct json_object* item = json_object_new_object();
    json_object_object_add(item, "type", json_object_new_string("text"));
    json_object_object_add(item, "text", json_object_new_string(value));
    json_object_array_add(call->content, item);
}

static void add_json(struct call* call, struct json_object* value){
    add_text(call, json_object_to_json_string_ext(value, JSON_C_TO_STRING_PLAIN | JSON_C_TO_STRING_NOSLASHESCAPE));
}

static char* encode_base64(const unsigned char* bytes, size_t n){
    static const char digits[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    char* encoded = malloc((n + 2) / 3 * 4 + 1), *at = encoded;
    if(!encoded) die("Out of memory");
    for(size_t i=0; i<n; i+=3){
        uint32_t group = bytes[i] << 16 | (i + 1 < n ? bytes[i + 1] << 8 : 0) | (i + 2 < n ? bytes[i + 2] : 0);
        *at++ = digits[group >> 18];
        *at++ = digits[group >> 12 & 63];
        *at++ = i + 1 < n ? digits[group >> 6 & 63] : '=';
        *at++ = i + 2 < n ? digits[group & 63] : '=';
    }
    *at = 0;
    return encoded;
}

/* Takes over picture */
static bool add_picture(struct call* call, cairo_surface_t* picture){
    if(!picture) return false;
    char* png;
    size_t size;
    FILE* stream = open_memstream(&png, &size);
    if(!stream) die("Out of memory");
    cairo_status_t status = cairo_surface_write_to_png_stream(picture, write_file, stream);
    if(fclose(stream) || status) die("Out of memory");
    cairo_surface_destroy(picture);

    char* encoded = encode_base64((unsigned char*)png, size);
    struct json_object* item = json_object_new_object();
    json_object_object_add(item, "type", json_object_new_string("image"));
    json_object_object_add(item, "data", json_object_new_string(encoded));
    json_object_object_add(item, "mimeType", json_object_new_string("image/png"));
    json_object_array_add(call->content, item);
    free(encoded);
    free(png);
    return true;
}

static double number_of(struct call* call, const char* key, double fallback){
    struct json_object* value = get(call->arguments, key);
    return value ? json_object_get_double(value) : fallback;
}

static const char* string_of(struct call* call, const char* key){
    return json_object_get_string(get(call->arguments, key));
}

/* Coordinates of the picture -> window, as text */
static void place(struct call* call, const char* key, char target[static 32]){
    snprintf(target, 32, "%.2f", number_of(call, key, 0.) / call->scale);
}

/* Among windows or layers */
static struct json_object* query_target(struct call* call, const char* kind){
    struct json_object* all = query(call->connection, kind, &call->error);
    struct json_object* target = all ? json_object_get(find_window(all, json_object_get_int64(get(call->arguments, "window")))) : NULL;
    json_object_put(all);
    return target;
}

static bool find_target(struct call* call){
    struct json_object* window = query_target(call, "windows");
    if(!window && !call->error) window = query_target(call, "layers");
    if(call->error) return false;
    if(window){
        double side = fmax(json_object_get_int(get(get(window, "size"), "width")), json_object_get_int(get(get(window, "size"), "height")));
        call->scale = side > PICTURE_SIDE ? PICTURE_SIDE / side : 1.;
        snprintf(call->window, sizeof(call->window), "%s", text(window, "id"));
    }else{
        call->error = strdup("There is no window with this id, see 'windows'");
    }
    json_object_put(window);
    return !call->error;
}

/* Until it is focused, or else until it is gone */
static bool wait_for_target(struct call* call, bool focused){
    for(double end=now_seconds() + REACTION_SECONDS; now_seconds() < end; sleep_msec(POLL_INTERVAL / 4)){
        struct json_object* window = query_target(call, "windows");
        bool done = focused ? json_object_get_boolean(get(window, "focused")) : !window;
        json_object_put(window);
        if(call->error) return false;
        if(done) return true;
    }
    return false;
}

static bool focus_target(struct call* call){
    if(!COMMAND(call->connection, &call->error, "window", call->window, "focus")) return false;
    if(wait_for_target(call, true)) return true;
    if(!call->error) call->error = strdup("The window does not take the focus");
    return false;
}

static bool add_window_picture(struct call* call){
    return add_picture(call, take_picture(call->connection, "window", call->window, PICTURE_SIDE, &call->error));
}

/* What most of the tools end with */
static bool finish(struct call* call, bool success){
    if(!success) return false;
    if(json_object_get_boolean(get(call->arguments, "screenshot"))) return add_window_picture(call);
    add_text(call, "Done");
    return true;
}

static struct json_object* summarize_window(struct json_object* window){
    struct json_object* summary = json_object_new_object();
    static const char* const keys[] = { "id", "title", "app_id", "pid", "size", "rect", "focused", "fullscreen", "floating", "workspace" };
    for(size_t i=0; i<sizeof(keys) / sizeof(keys[0]); i++) json_object_object_add(summary, keys[i], json_object_get(get(window, keys[i])));
    static const char* const optional[] = { "marks", "hidden", "scratchpad", "pinned" };
    for(size_t i=0; i<sizeof(optional) / sizeof(optional[0]); i++){
        struct json_object* value = get(window, optional[i]);
        bool is_set = json_object_is_type(value, json_type_array) ? json_object_array_length(value) > 0 : json_object_get_boolean(value);
        if(is_set) json_object_object_add(summary, optional[i], json_object_get(value));
    }
    struct json_object* outputs = get(window, "outputs");
    json_object_object_add(summary, "visible", json_object_new_boolean(outputs && json_object_array_length(outputs) > 0));
    return summary;
}

static bool run_windows(struct call* call){
    struct json_object* windows = query(call->connection, "windows", &call->error);
    if(!windows) return false;

    /* Blocks are known by the frontend only */
    char* ignored = NULL;
    struct json_object* views = NULL;
    command(call->connection, 1, (const char*[]){ "views" }, &views, &ignored);
    free(ignored);
    struct json_object* parsed = views ? json_tokener_parse(json_object_get_string(views)) : NULL;
    json_object_put(views);

    struct json_object* summaries = json_object_new_array();
    for(size_t i=0; i<json_object_array_length(windows); i++){
        struct json_object* window = json_object_array_get_idx(windows, i);
        struct json_object* summary = summarize_window(window);
        struct json_object* view = json_object_is_type(parsed, json_type_array) ? find_window(parsed, json_object_get_int64(get(window, "id"))) : NULL;
        static const char* const keys[] = { "block", "block_name", "i", "j", "w", "h" };
        for(size_t k=0; view && k<sizeof(keys) / sizeof(keys[0]); k++) json_object_object_add(summary, keys[k], json_object_get(get(view, keys[k])));
        json_object_array_add(summaries, summary);
    }
    add_json(call, summaries);
    json_object_put(summaries);
    json_object_put(parsed);
    json_object_put(windows);
    return true;
}

static bool crop(cairo_surface_t** picture, struct json_object* region, double scale){
    double values[4];
    for(int i=0; i<4; i++) values[i] = json_object_get_double(json_object_array_get_idx(region, i)) / scale;
    double x = fmax(0., floor(values[0])), y = fmax(0., floor(values[1]));
    double width = fmin(cairo_image_surface_get_width(*picture) - x, ceil(values[2])), height = fmin(cairo_image_surface_get_height(*picture) - y, ceil(values[3]));
    if(!(width >= 1. && height >= 1.)) return false;
    double zoom = fmin(1., PICTURE_SIDE / fmax(width, height));
    cairo_surface_t* part = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, ceil(width * zoom), ceil(height * zoom));
    cairo_t* cairo = cairo_create(part);
    cairo_scale(cairo, zoom, zoom);
    cairo_set_source_surface(cairo, *picture, -x, -y);
    cairo_paint(cairo);
    cairo_destroy(cairo);
    cairo_surface_destroy(*picture);
    *picture = part;
    return true;
}

static bool run_screenshot(struct call* call){
    struct json_object* region = get(call->arguments, "region");
    bool of_window = get(call->arguments, "window");
    const char* output = string_of(call, "output");
    if(output && of_window){
        call->error = strdup("Expected either window or output");
        return false;
    }
    if(!region) return of_window ? find_target(call) && add_window_picture(call) :
        add_picture(call, output ? take_picture(call->connection, "output", output, PICTURE_SIDE, &call->error) : take_screen(call->connection, PICTURE_SIDE, &call->error));

    if(!of_window || json_object_array_length(region) != 4){
        call->error = strdup("region is [x, y, width, height], and needs a window");
        return false;
    }
    if(!find_target(call)) return false;
    cairo_surface_t* picture = take_picture(call->connection, "window", call->window, 0, &call->error);
    if(picture && !crop(&picture, region, call->scale)){
        cairo_surface_destroy(picture);
        call->error = strdup("The region is not part of the window");
        return false;
    }
    return add_picture(call, picture);
}

static bool in_overview(struct connection* connection){
    char* ignored = NULL;
    struct json_object* workspaces = query(connection, "workspaces", &ignored);
    free(ignored);
    bool overview = false;
    for(size_t i=0; workspaces && i<json_object_array_length(workspaces); i++){
        overview = overview || json_object_get_boolean(get(json_object_array_get_idx(workspaces, i), "overview"));
    }
    json_object_put(workspaces);
    return overview;
}

static bool run_overview(struct call* call){
    bool already = in_overview(call->connection);
    if(!already && !COMMAND(call->connection, &call->error, "toggle_overview")) return false;
    bool success = add_picture(call, take_screen(call->connection, PICTURE_SIDE, &call->error)) && run_windows(call);
    char* ignored = NULL;
    if(!already) COMMAND(call->connection, &ignored, "toggle_overview");
    free(ignored);
    return success;
}

static bool add_window(struct call* call, struct json_object* window){
    struct json_object* summary = summarize_window(window);
    add_json(call, summary);
    json_object_put(summary);
    snprintf(call->window, sizeof(call->window), "%s", text(window, "id"));
    json_object_put(window);
    return !json_object_get_boolean(get(call->arguments, "screenshot")) || add_window_picture(call);
}

static double seconds_of(struct call* call){
    return fmax(0., fmin(MAX_WAIT_SECONDS, number_of(call, "seconds", WAIT_SECONDS)));
}

static bool run_open(struct call* call){
    struct json_object* window = open_program(call->connection, string_of(call, "command"), seconds_of(call), &call->error);
    if(window) return add_window(call, window);
    if(!call->error) call->error = strdup("The program has been started, but there is no new window. It might have used an existing one, see 'windows'");
    return false;
}

static bool run_wait(struct call* call){
    if(!get(call->arguments, "text")){
        sleep_msec(seconds_of(call) * 1000);
        add_text(call, "Done");
        return true;
    }
    struct json_object* window = wait_for_window(call->connection, NULL, string_of(call, "text"), seconds_of(call), &call->error);
    if(window) return add_window(call, window);
    if(!call->error) call->error = strdup("There is still no such window");
    return false;
}

static bool run_click(struct call* call){
    if(!find_target(call)) return false;
    char x[32], y[32], count[16];
    const char* button = string_of(call, "button");
    place(call, "x", x);
    place(call, "y", y);
    snprintf(count, sizeof(count), "%d", (int)number_of(call, "count", 1.));
    return finish(call, COMMAND(call->connection, &call->error, "window", call->window, "click", x, y, button ? button : "left", count));
}

static bool run_hover(struct call* call){
    if(!find_target(call)) return false;
    char x[32], y[32];
    place(call, "x", x);
    place(call, "y", y);
    return finish(call, COMMAND(call->connection, &call->error, "window", call->window, "hover", x, y));
}

static bool run_scroll(struct call* call){
    if(!find_target(call)) return false;
    char x[32], y[32], down[32], right[32];
    place(call, "x", x);
    place(call, "y", y);
    snprintf(down, sizeof(down), "%.2f", number_of(call, "down", 0.));
    snprintf(right, sizeof(right), "%.2f", number_of(call, "right", 0.));
    return finish(call, COMMAND(call->connection, &call->error, "window", call->window, "scroll", x, y, down, right));
}

static bool run_drag(struct call* call){
    if(!find_target(call)) return false;
    double from[] = { number_of(call, "x", 0.) / call->scale, number_of(call, "y", 0.) / call->scale };
    double to[] = { number_of(call, "to_x", 0.) / call->scale, number_of(call, "to_y", 0.) / call->scale };
    return finish(call, drag(call->connection, call->window, from, to, &call->error));
}

static bool run_type(struct call* call){
    return find_target(call) && finish(call, COMMAND(call->connection, &call->error, "window", call->window, "type", string_of(call, "text")));
}

static bool collect_words(struct call* call, struct json_object* array, const char** words, size_t* n_words){
    for(size_t i=0; array && i<json_object_array_length(array); i++){
        if(*n_words == MAX_WORDS){
            call->error = strdup("Too many of them");
            return false;
        }
        const char* word = json_object_get_string(json_object_array_get_idx(array, i));
        words[(*n_words)++] = word ? word : "";
    }
    return true;
}

/*
 * Key bindings of newm, which are written like "L-S-h" or "L-a n". Models write "super+shift+h", or "super" and "h"
 */
struct press {
    unsigned modifiers;
    char key[32]; // Empty for modifiers on their own
};

static const struct { const char* name; char letter; } modifiers[] = {
    { "super", 'L' }, { "meta", 'L' }, { "cmd", 'L' }, { "win", 'L' }, { "logo", 'L' }, { "ctrl", 'C' }, { "control", 'C' }, { "alt", 'A' }, { "shift", 'S' }
};

static unsigned to_mask(char letter){
    return 1u << (letter - 'A');
}

static unsigned find_modifier(const char* name, size_t length, bool is_letter){
    for(size_t i=0; i<sizeof(modifiers) / sizeof(modifiers[0]); i++){
        if(is_letter ? length == 1 && *name == modifiers[i].letter : length == strlen(modifiers[i].name) && !strncasecmp(name, modifiers[i].name, length)){
            return to_mask(modifiers[i].letter);
        }
    }
    return 0;
}

static struct press parse_press(const char* text){
    struct press press = { 0 };
    bool is_binding = text[0] && text[1] == '-';
    const char* end;
    unsigned modifier;
    while((end = strchr(text, is_binding ? '-' : '+')) && (modifier = find_modifier(text, end - text, is_binding))){
        press.modifiers |= modifier;
        text = end + 1;
    }
    if(!is_binding && (modifier = find_modifier(text, strlen(text), false))){
        press.modifiers |= modifier;
        text = "";
    }
    if(is_binding && isupper((unsigned char)text[0]) && !text[1]) press.modifiers |= to_mask('S');
    snprintf(press.key, sizeof(press.key), "%s", !strcasecmp(text, "enter") ? "Return" : !strcasecmp(text, "esc") ? "Escape" : text);
    return press;
}

/* join: "super", "h" is a single one */
static size_t parse_presses(const char* text, bool join, struct press* presses, size_t n){
    char* copy = strdup(text), *rest = copy, *word;
    if(!copy) die("Out of memory");
    while(n < MAX_PRESSES && (word = strsep(&rest, " "))){
        if(!*word) continue;
        struct press press = parse_press(word);
        if(join && n > 0 && !presses[n - 1].key[0]) press.modifiers |= presses[--n].modifiers;
        presses[n++] = press;
    }
    free(copy);
    return n;
}

/* The longest one these begin with, NULL if there is none. Owned by the caller */
static char* find_binding(struct call* call, const struct press* presses, size_t n){
    struct json_object* bindings = query(call->connection, "binds", &call->error);
    const char* found = NULL;
    size_t longest = 0;
    for(size_t i=0; i<json_object_array_length(bindings); i++){
        const char* keys = text(json_object_array_get_idx(bindings, i), "keys");
        struct press steps[MAX_PRESSES];
        size_t n_steps = parse_presses(keys, false, steps, 0), same = 0;
        while(same < n_steps && same < n && steps[same].modifiers == presses[same].modifiers && !strcasecmp(steps[same].key, presses[same].key)) same++;
        if(same < n_steps || same <= longest) continue;
        longest = same;
        found = keys;
    }
    char* binding = found ? strdup(found) : NULL;
    json_object_put(bindings);
    return binding;
}

static bool check_keys(struct call* call, const char** keys, size_t n_keys){
    struct press presses[MAX_PRESSES];
    size_t n = 0;
    for(size_t i=0; i<n_keys; i++) n = parse_presses(keys[i], true, presses, n);
    for(size_t i=0; i<n && !call->error; i++){
        if(!(presses[i].modifiers & to_mask('L'))) continue;
        char* binding = find_binding(call, presses + i, n - i);
        if(binding && asprintf(&call->error, "This is a key binding of newm, windows do not get it. Nothing has been pressed. Use the tool 'action' instead, with "
                "{\"name\": \"press_binding\", \"arguments\": [\"%s\"]}", binding) < 0) die("Out of memory");
        free(binding);
    }
    for(size_t i=0; i + 1<n_keys && !call->error; i++){
        /* Alt on its own opens menus */
        unsigned modifier = find_modifier(keys[i], strlen(keys[i]), false);
        if(!modifier || modifier == to_mask('A') || find_modifier(keys[i + 1], strlen(keys[i + 1]), false)) continue;
        if(asprintf(&call->error, "Nothing has been pressed. Keys to be pressed together are a single string: \"%s+%s\"", keys[i], keys[i + 1]) < 0) die("Out of memory");
    }
    return !call->error;
}

static bool run_key(struct call* call){
    if(!find_target(call)) return false;
    const char* words[MAX_WORDS] = { "window", call->window, "key" };
    size_t n_words = 3;
    return collect_words(call, get(call->arguments, "keys"), words, &n_words) && check_keys(call, words + 3, n_words - 3) &&
        finish(call, command(call->connection, n_words, words, NULL, &call->error));
}

static bool run_window(struct call* call){
    if(!find_target(call)) return false;
    const char* action = string_of(call, "action");
    if(strcmp(action, "close")){
        return finish(call, focus_target(call) && (!strcmp(action, "focus") ||
                COMMAND(call->connection, &call->error, "window", call->window, "fullscreen", !strcmp(action, "fullscreen") ? "on" : "off")));
    }
    if(!COMMAND(call->connection, &call->error, "window", call->window, "close")) return false;
    bool closed = wait_for_target(call, false);
    if(call->error) return false;
    add_text(call, closed ? "Done" : "The window is still open, it might be asking something");
    return closed || add_window_picture(call);
}

static bool run_arrange(struct call* call){
    struct json_object* places = get(call->arguments, "windows"), *windows = query(call->connection, "windows", &call->error);
    for(size_t i=0; !call->error && i<json_object_array_length(places); i++){
        struct json_object* id = get(json_object_array_get_idx(places, i), "id");
        if(!id || !find_window(windows, json_object_get_int64(id))) call->error = strdup("Each of the windows needs the id of an open one, see 'windows'");
    }
    json_object_put(windows);
    if(call->error || !COMMAND(call->connection, &call->error, "arrange", json_object_to_json_string(places))) return false;
    sleep_msec(SETTLE_INTERVAL); // It is applied with the next frame
    return run_windows(call);
}

static bool run_state(struct call* call){
    struct json_object* state = query(call->connection, string_of(call, "what"), &call->error);
    if(!state) return false;
    add_json(call, state);
    json_object_put(state);
    return true;
}

/* However the keys are written */
static bool press_binding(struct call* call, const char** keys, size_t n_keys){
    struct press presses[MAX_PRESSES];
    size_t n = 0;
    for(size_t i=0; i<n_keys; i++) n = parse_presses(keys[i], true, presses, n);
    char* binding = find_binding(call, presses, n);
    if(!binding && !call->error) call->error = strdup("There is no such key binding, see the tool 'state' with {\"what\": \"binds\"}");
    bool success = binding && COMMAND(call->connection, &call->error, "press_binding", binding);
    free(binding);
    return success;
}

static bool run_action(struct call* call){
    const char* words[MAX_WORDS] = { string_of(call, "name") };
    size_t n_words = 1;
    struct json_object* answer = NULL;
    if(!collect_words(call, get(call->arguments, "arguments"), words, &n_words)) return false;
    if(get(call->arguments, "window") && !(find_target(call) && focus_target(call))) return false;
    bool is_binding = !strcmp(words[0], "press_binding") || !strcmp(words[0], "press-binding");
    if(!(is_binding ? press_binding(call, words + 1, n_words - 1) : command(call->connection, n_words, words, &answer, &call->error))) return false;
    add_text(call, answer ? json_object_get_string(answer) : "Done");
    json_object_put(answer);
    return !json_object_get_boolean(get(call->arguments, "screenshot")) || add_picture(call, take_screen(call->connection, PICTURE_SIDE, &call->error));
}

static bool switched_on_here = false; // By the agent, and not turned off by it

static bool run_power(struct call* call){
    bool on = json_object_get_boolean(get(call->arguments, "on"));
    switched_on_here = on && (switched_on_here || !is_switched_on());
    if(!switch_to(on)) return asprintf(&call->error, "Could not switch it: %m") < 0;
    add_text(call, on ? "The tools can be used now. Turn them off as soon as you are done" : "Off");
    return true;
}

#define WINDOW "\"window\": {\"type\": \"integer\", \"description\": \"id of the window\"}"
#define POINT "\"x\": {\"type\": \"number\", \"description\": \"Pixels of the screenshot of the window, from the left\"}, " \
    "\"y\": {\"type\": \"number\", \"description\": \"From the top\"}"
#define SCREENSHOT "\"screenshot\": {\"type\": \"boolean\", \"description\": \"Return a picture of the window afterwards\"}"
#define SCHEMA(properties, required) "{\"type\": \"object\", \"additionalProperties\": false, \"properties\": {" properties "}, \"required\": [" required "]}"
#define SECONDS "\"seconds\": {\"type\": \"number\", \"description\": \"At most, 15 by default\"}"

static const struct tool {
    const char* name;
    const char* description;
    const char* schema;
    bool reads_only;
    bool (*run)(struct call* call);
} tools[] = {
    { "power", "Turn the other tools on before using the desktop, and off as soon as you are done with it. They are off by default.",
        SCHEMA("\"on\": {\"type\": \"boolean\"}", "\"on\""), false, run_power },
    { "windows", "List all open windows, topmost first: id, title, app, block (group), whether it is visible, focused etc. rect is the place on the "
        "screen in pixels, size the one of the window itself. i, j, w, h are column, row, width and height in tiles "
        "(w and h in pixels if floating). marks are names given to it, hidden ones are in the scratchpad until they are focused, "
        "a pinned one stays at the left or right edge of the screen.", SCHEMA("", ""), true, run_windows },
    { "overview", "Picture of the desktop with all windows zoomed out, and the list of them.", SCHEMA("", ""), true, run_overview },
    { "screenshot", "Picture of a window, even if it is covered or not on the screen. Without window it is the one of the screen, whose "
        "coordinates cannot be used for clicking, output is another one than that with the pointer. "
        "region returns a part in full resolution, to read small text.",
        SCHEMA(WINDOW ", \"output\": {\"type\": \"string\"}, "
            "\"region\": {\"type\": \"array\", \"items\": {\"type\": \"number\"}, \"description\": \"[x, y, width, height] in pixels of the "
            "whole picture\"}", ""), true, run_screenshot },
    { "open", "Run a shell command, e.g. a browser, and wait for its window. Returns the window.",
        SCHEMA("\"command\": {\"type\": \"string\"}, " SECONDS ", " SCREENSHOT, "\"command\""), false, run_open },
    { "wait", "Wait until the title or app_id of a window contains the text, e.g. for a page to be loaded. Without text just wait.",
        SCHEMA("\"text\": {\"type\": \"string\"}, " SECONDS ", " SCREENSHOT, ""), true, run_wait },
    { "click", "Click into a window. This focuses it, the pointer of the user is not moved.",
        SCHEMA(WINDOW ", " POINT ", \"button\": {\"type\": \"string\", \"enum\": [\"left\", \"right\", \"middle\"]}, \"count\": {\"type\": \"integer\", "
            "\"description\": \"2 for a double click, at most 3\"}, " SCREENSHOT, "\"window\", \"x\", \"y\""), false, run_click },
    { "hover", "Move the pointer there without clicking.", SCHEMA(WINDOW ", " POINT ", " SCREENSHOT, "\"window\", \"x\", \"y\""), false, run_hover },
    { "scroll", "Turn the wheel over a place.", SCHEMA(WINDOW ", " POINT ", \"down\": {\"type\": \"number\", \"description\": \"Steps, negative is up. "
            "Three are about a third of a page\"}, \"right\": {\"type\": \"number\"}, " SCREENSHOT, "\"window\", \"x\", \"y\""), false, run_scroll },
    { "drag", "Press the left button at x, y and release it at to_x, to_y.",
        SCHEMA(WINDOW ", " POINT ", \"to_x\": {\"type\": \"number\"}, \"to_y\": {\"type\": \"number\"}, " SCREENSHOT,
            "\"window\", \"x\", \"y\", \"to_x\", \"to_y\""), false, run_drag },
    { "type", "Type text into what has the keyboard focus in the window, any Unicode. A line break is the enter key.",
        SCHEMA(WINDOW ", \"text\": {\"type\": \"string\"}, " SCREENSHOT, "\"window\", \"text\""), false, run_type },
    { "key", "Press keys or combinations one after the other, e.g. [\"ctrl+l\"], [\"Tab\", \"Tab\", \"enter\"], [\"ctrl+shift+t\"], [\"F5\"]. "
        "Keys pressed together are one string: [\"ctrl+l\"], not [\"ctrl\", \"l\"]. Only the window gets them: For shortcuts of the desktop, e.g. super+space, "
        "use the tool action with press_binding.",
        SCHEMA(WINDOW ", \"keys\": {\"type\": \"array\", \"items\": {\"type\": \"string\"}}, " SCREENSHOT, "\"window\", \"keys\""), false, run_key },
    { "arrange", "Move and resize any number of windows at once. Those not mentioned stay where they are, windows on the same tile are stacked. "
        "Returns all windows, as empty rows and columns are removed.",
        SCHEMA("\"windows\": {\"type\": \"array\", \"items\": {\"type\": \"object\", \"properties\": {\"id\": {\"type\": \"integer\"}, "
            "\"i\": {\"type\": \"number\", \"description\": \"Column\"}, \"j\": {\"type\": \"number\", \"description\": \"Row\"}, "
            "\"w\": {\"type\": \"number\", \"description\": \"Columns, or pixels if floating\"}, \"h\": {\"type\": \"number\"}, "
            "\"tiled\": {\"type\": \"boolean\"}, \"workspace\": {\"type\": \"integer\"}}, \"required\": [\"id\"]}, "
            "\"description\": \"What is left out does not change\"}", "\"windows\""), false, run_arrange },
    { "state", "What else there is: outputs (screens), workspaces, layers (bars, launchers, notifications; their id can be used as window for "
        "screenshot, click, type etc.), binds (key bindings of the user, run one with the action press_binding <keys>), inputs, locked.",
        SCHEMA("\"what\": {\"type\": \"string\", \"enum\": [\"outputs\", \"workspaces\", \"layers\", \"binds\", \"inputs\", \"locked\"]}", "\"what\""),
        true, run_state },
    { "window", "Focus (i.e. show it), close, or make it fullscreen.",
        SCHEMA(WINDOW ", \"action\": {\"type\": \"string\", \"enum\": [\"focus\", \"close\", \"fullscreen\", \"leave_fullscreen\"]}, " SCREENSHOT,
            "\"window\", \"action\""), false, run_window },
    { "action", "Run a shortcut of the desktop: name press_binding, arguments [\"super+space\"]. The tool state lists them as binds, L is super. "
        "Launchers and bars it opens are not among the windows but the layers of state, their id can be used as window. "
        "Or anything else newm can do with the window (by default the focused one) or the view, e.g. move_focused_view 1 0 (columns, rows), resize_focused_view 1 0, "
        "toggle_focused_view_floating, pin_focused_view left (or right, once more to undo it), move_to_scratchpad (hide it), mark <name>, "
        "unmark <name>, focus_mark <name>, move 1 0 (focus the next window), basic_scale 1 (zoom out), toggle_overview, group_focused_view, "
        "name-block <name>, update_config (load the configuration again). screenshot is one of the whole screen.",
        SCHEMA(WINDOW ", " SCREENSHOT ", \"name\": {\"type\": \"string\"}, \"arguments\": {\"type\": \"array\", \"items\": {\"type\": [\"string\", \"number\"]}}",
            "\"name\""), false, run_action },
};
#define N_TOOLS (sizeof(tools) / sizeof(tools[0]))

static bool has_type(struct json_object* value, const char* type){
    if(!strcmp(type, "string")) return json_object_is_type(value, json_type_string);
    if(!strcmp(type, "boolean")) return json_object_is_type(value, json_type_boolean);
    if(!strcmp(type, "array")) return json_object_is_type(value, json_type_array);
    if(!strcmp(type, "integer")) return json_object_is_type(value, json_type_int);
    return json_object_is_type(value, json_type_int) || (json_object_is_type(value, json_type_double) && isfinite(json_object_get_double(value)));
}

static bool is_one_of(struct json_object* value, struct json_object* choices){
    for(size_t i=0; i<json_object_array_length(choices); i++) if(json_object_equal(json_object_array_get_idx(choices, i), value)) return true;
    return false;
}

/* As far as the schemas above need it. Returns what is wrong */
static char* check_arguments(struct json_object* arguments, struct json_object* schema){
    char* error = NULL;
    struct json_object* properties = get(schema, "properties"), *required = get(schema, "required");
    for(size_t i=0; i<json_object_array_length(required); i++){
        const char* name = json_object_get_string(json_object_array_get_idx(required, i));
        if(!get(arguments, name)) return asprintf(&error, "%s is missing", name) < 0 ? NULL : error;
    }
    json_object_object_foreach(arguments, name, value){
        struct json_object* property = get(properties, name);
        if(!property) return asprintf(&error, "There is no argument %s", name) < 0 ? NULL : error;
        const char* type = text(property, "type");
        if(!has_type(value, type)) return asprintf(&error, "%s has to be of type %s", name, type) < 0 ? NULL : error;
        struct json_object* choices = get(property, "enum");
        if(choices && !is_one_of(value, choices)) return asprintf(&error, "%s has to be one of %s", name, json_object_to_json_string(choices)) < 0 ? NULL : error;
    }
    return NULL;
}

static struct json_object* new_result(void){
    struct json_object* result = json_object_new_object();
    json_object_object_add(result, "resultType", json_object_new_string("complete"));
    return result;
}

static struct json_object* call_tool(const char* path, const struct tool* tool, struct json_object* arguments){
    struct json_object* none = json_object_new_object();
    struct json_object* schema = parse_constant(tool->schema);
    struct call call = { .arguments = arguments ? arguments : none, .content = json_object_new_array(), .scale = 1. };
    call.error = check_arguments(call.arguments, schema);
    if(!call.error && tool->run != run_power && !is_switched_on()){
        call.error = strdup("The tools for the desktop are off. If the task needs them, turn them on with 'power', and off again when you are done");
    }
    bool success = false;
    if(!call.error){
        /* Each time, as newm may have been restarted */
        const char* error;
        struct connection connection = { .fd = connect_to(path, &error) };
        call.connection = &connection;
        if(connection.fd >= 0){
            success = (*tool->run)(&call);
            close_connection(&connection);
        }else{
            call.error = strdup(error);
        }
    }
    if(!success) add_text(&call, call.error ? call.error : "Failed");
    free(call.error);
    json_object_put(schema);
    json_object_put(none);

    struct json_object* result = new_result();
    json_object_object_add(result, "content", call.content);
    json_object_object_add(result, "isError", json_object_new_boolean(!success));
    return result;
}

static void add_caching(struct json_object* result){
    json_object_object_add(result, "ttlMs", json_object_new_int(3600000));
    json_object_object_add(result, "cacheScope", json_object_new_string("public"));
}

static struct json_object* list_tools(void){
    struct json_object* list = json_object_new_array();
    for(size_t i=0; i<N_TOOLS; i++){
        struct json_object* tool = json_object_new_object();
        json_object_object_add(tool, "name", json_object_new_string(tools[i].name));
        json_object_object_add(tool, "description", json_object_new_string(tools[i].description));
        json_object_object_add(tool, "inputSchema", parse_constant(tools[i].schema));
        struct json_object* annotations = json_object_new_object();
        json_object_object_add(annotations, "readOnlyHint", json_object_new_boolean(tools[i].reads_only));
        json_object_object_add(tool, "annotations", annotations);
        json_object_array_add(list, tool);
    }
    struct json_object* result = new_result();
    json_object_object_add(result, "tools", list);
    add_caching(result);
    return result;
}

static struct json_object* list_versions(void){
    struct json_object* versions = json_object_new_array();
    json_object_array_add(versions, json_object_new_string(MODERN_VERSION));
    for(size_t i=0; i<N_LEGACY_VERSIONS; i++) json_object_array_add(versions, json_object_new_string(legacy_versions[i]));
    return versions;
}

/* Both what initialize and server/discover tell */
static struct json_object* describe_server(struct json_object** info){
    struct json_object* result = new_result();
    json_object_object_add(result, "capabilities", parse_constant("{\"tools\": {}}"));
    json_object_object_add(result, "instructions", json_object_new_string(instructions));
    *info = json_object_new_object();
    json_object_object_add(*info, "name", json_object_new_string("newm"));
    json_object_object_add(*info, "version", json_object_new_string(NEWM_CORE_VERSION));
    return result;
}

static struct json_object* new_error(int code, const char* message, struct json_object* data){
    struct json_object* error = json_object_new_object();
    json_object_object_add(error, "code", json_object_new_int(code));
    json_object_object_add(error, "message", json_object_new_string(message));
    if(data) json_object_object_add(error, "data", data);
    return error;
}

/* Returns the result, or else sets error */
static struct json_object* handle(const char* path, const char* method, struct json_object* params, struct json_object** error){
    struct json_object* info, *result;
    const char* version = json_object_get_string(get(get(params, "_meta"), "io.modelcontextprotocol/protocolVersion"));
    if(version && strcmp(version, MODERN_VERSION)){
        struct json_object* data = json_object_new_object();
        json_object_object_add(data, "supported", list_versions());
        json_object_object_add(data, "requested", json_object_new_string(version));
        *error = new_error(UNSUPPORTED_VERSION, "Unsupported protocol version", data);
        return NULL;
    }

    if(!strcmp(method, "initialize")){
        const char* requested = text(params, "protocolVersion"), *chosen = legacy_versions[0];
        for(size_t i=0; i<N_LEGACY_VERSIONS; i++) if(!strcmp(legacy_versions[i], requested)) chosen = legacy_versions[i];
        result = describe_server(&info);
        json_object_object_add(result, "protocolVersion", json_object_new_string(chosen));
        json_object_object_add(result, "serverInfo", info);
        return result;
    }
    if(!strcmp(method, "server/discover")){
        result = describe_server(&info);
        json_object_object_add(result, "supportedVersions", list_versions());
        struct json_object* meta = json_object_new_object();
        json_object_object_add(meta, "io.modelcontextprotocol/serverInfo", info);
        json_object_object_add(result, "_meta", meta);
        add_caching(result);
        return result;
    }
    if(!strcmp(method, "ping")) return new_result();
    if(!strcmp(method, "tools/list")) return list_tools();
    if(!strcmp(method, "tools/call")){
        const char* name = text(params, "name");
        struct json_object* arguments = get(params, "arguments");
        for(size_t i=0; i<N_TOOLS; i++){
            if(strcmp(tools[i].name, name)) continue;
            if(!arguments || json_object_is_type(arguments, json_type_object)) return call_tool(path, &tools[i], arguments);
            *error = new_error(INVALID_PARAMS, "arguments have to be an object", NULL);
            return NULL;
        }
        *error = new_error(INVALID_PARAMS, "Unknown tool", NULL);
        return NULL;
    }
    *error = new_error(UNKNOWN_METHOD, "Unknown method", NULL);
    return NULL;
}

int agent_serve_mcp(const char* path){
    char* line = NULL;
    size_t capacity = 0;
    while(getline(&line, &capacity, stdin) > 0){
        struct json_object* message = json_tokener_parse(line);
        struct json_object *id = NULL, *error = NULL, *result = NULL;
        const char* method = json_object_is_type(message, json_type_object) ? json_object_get_string(get(message, "method")) : NULL;
        bool has_id = json_object_is_type(message, json_type_object) && json_object_object_get_ex(message, "id", &id);
        if(method && !has_id){
            json_object_put(message); // A notification
            continue;
        }

        if(method) result = handle(path, method, get(message, "params"), &error);
        else error = message ? new_error(INVALID_REQUEST, "Invalid request", NULL) : new_error(PARSE_ERROR, "Invalid JSON", NULL);
        struct json_object* reply = json_object_new_object();
        json_object_object_add(reply, "jsonrpc", json_object_new_string("2.0"));
        json_object_object_add(reply, "id", json_object_get(id));
        json_object_object_add(reply, error ? "error" : "result", error ? error : result);
        puts(json_object_to_json_string_ext(reply, JSON_C_TO_STRING_PLAIN | JSON_C_TO_STRING_NOSLASHESCAPE));
        if(fflush(stdout)) die("Could not reply: %m");
        json_object_put(reply);
        json_object_put(message);
    }
    free(line);
    if(switched_on_here && !switch_to(false)) die("Could not switch it off: %m");
    return EXIT_SUCCESS;
}
