#define _GNU_SOURCE

#include <errno.h>
#include <fcntl.h>
#include <gio/gdesktopappinfo.h>
#include <math.h>
#include <png.h>
#include <poll.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include "agent.h"
#include "connection.h"
#include "minmax.h"
#include "toon.h"

#define PICTURE_SIDE 1568 // Larger ones are scaled down by models on their own, coordinates would not match any more
#define PICTURE_PATCHES 1568 // The same for what they see at once
#define PATCH 28 // Pixels, what models divide pictures into. Each costs a token
#define ZOOM 4. // How much larger a part is than in the whole picture at most, text is not easier to read beyond
#define ZOOM_PATCHES 256 // As far as a part is enlarged, more of it is shown as it is
#define CHANGE_MARGIN 2 // Patches around what has changed
#define CHANGE_PARTS 4 // Each is a picture. If there are more, those next to each other are one
#define CHANGE_LIMIT .5 // Of the patches of the whole picture, which is shown if there are more
#define SETTLE_INTERVAL 120 // ms without any change, also for programs to react
#define SETTLE_LIMIT 1500 // ms, for what never stops moving
#define STILL_SECONDS .4 // Until something is taken as loaded: Between two changes meanwhile it is less, between those of a blinking cursor more
#define LOOK_INTERVAL 100 // ms, windows out of sight only draw when they are looked at
#define WAIT_SECONDS 15
#define MAX_WAIT_SECONDS 120
#define REACTION_SECONDS 1. // Until a window has the focus, or is gone
#define BINDING_SECONDS .5 // Until a key binding has moved the focus, e.g. to a launcher
#define KEY_SECONDS .12 // The same for other keys
#define LAUNCH_SECONDS 3. // Until there is the window of what a launcher has started
#define FOCUS_INTERVAL 20 // ms
#define NOT_FOUND 127 // Exit status of a shell
#define DRAG_STEPS 12
#define DRAG_INTERVAL 15 // ms
#define PASSWORD_SECONDS 30. // PAM takes its time to refuse one
#define MAX_WORDS 32
#define MAX_COPIED (1 << 20)
#define COPY_TIMEOUT 2000 // ms
#define COPY_SECONDS 1. // Until a program has copied what it was told to

static void sleep_msec(int msec){
    nanosleep(&(struct timespec){ .tv_sec = msec / 1000, .tv_nsec = msec % 1000 * 1000000L }, NULL);
}

static double now_seconds(void){
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    return now.tv_sec + now.tv_nsec / 1e9;
}

/*
 * Requests. The error is owned by the caller
 */
static bool ask(struct connection* connection, const char* kind, struct json_object* request, struct json_object** answer, char** error){
    send_request(connection, kind, request);
    struct json_object* reply;
    while((reply = receive(connection)) && !strcmp(text(reply, "type"), "event")) json_object_put(reply);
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

/* Whether the user allows agents to use the desktop. newm knows it, as only the password turns it on */
static bool is_allowed(struct connection* connection){
    char* error = NULL;
    struct json_object* answer = query(connection, "agents", &error);
    bool allowed = json_object_get_boolean(get(answer, "allowed"));
    json_object_put(answer);
    free(error);
    return allowed;
}

/* What has the keyboard, or why this is not known */
static char* get_focus(struct connection* connection){
    char* error = NULL;
    struct json_object* answer = NULL;
    if(!command(connection, 2, (const char*[]){ "keyboard", "focus" }, &answer, &error)) return error;
    char* focus = strdup(json_object_get_string(answer));
    json_object_put(answer);
    return focus;
}

/*
 * Pictures
 */
struct picture {
    FILE* file; // Pixels, NULL if there is none
    int width, height;
};

/* Pixels of the whole picture, and how much larger than there. 0 is as it suits best */
struct region {
    double x, y, width, height, zoom;
};

struct box {
    int left, top, right, bottom; // The last two are not part of it
};

/* What a tool shows: All of a window or output, a region of it somebody has asked for, or what has changed */
struct sight {
    struct picture pictures[CHANGE_PARTS];
    size_t n_pictures;
    bool is_same; // As the last one, there is no picture then
    struct region regions[CHANGE_PARTS]; // One for each picture if it is what has changed
    size_t n_regions;

    uint64_t* patches; // Hashes, of the whole picture. NULL if somebody has asked for a region
    int columns, rows;
    char of[80]; // Which window or output
};

/* A window or output, or a part of it: Pixels in full size, and how large they are in the picture */
struct frame {
    double x, y, width, height, scale;
    bool is_part;
};

static int count_patches(double pixels){
    return (fmax(1., round(pixels)) + PATCH - 1) / PATCH;
}

static int count_patches_of(const struct frame* frame, double scale){
    return count_patches(frame->width * scale) * count_patches(frame->height * scale);
}

/* The longest side with at most so many patches */
static int fit(const struct frame* frame, int max_patches){
    double longest = fmax(frame->width, frame->height);
    int least = 1, most = PICTURE_SIDE;
    while(least < most){
        int side = (least + most + 1) / 2;
        if(count_patches_of(frame, side / longest) <= max_patches) least = side;
        else most = side - 1;
    }
    return least;
}

static double fitting_scale(const struct frame* frame, int max_patches){
    return fit(frame, max_patches) / fmax(frame->width, frame->height);
}

static bool measure(struct connection* connection, const char* kind, const char* name, struct frame* whole, char** error){
    struct json_object* size = NULL;
    int width = 0, height = 0;
    if(!command(connection, 3, (const char*[]){ kind, name, "size" }, &size, error)) return false;
    sscanf(json_object_get_string(size), "%dx%d", &width, &height);
    json_object_put(size);
    *whole = (struct frame){ .width = fmax(1., width), .height = fmax(1., height) };
    whole->scale = fmin(1., fitting_scale(whole, PICTURE_PATCHES));
    return true;
}

/* The same region always results in the same frame */
static struct frame get_part(const struct frame* whole, const struct region* region){
    const double slack = 1e-6; // Of the division, a pixel more may be another row of patches
    struct frame part = { .x = fmax(0., floor(region->x / whole->scale + slack)), .y = fmax(0., floor(region->y / whole->scale + slack)), .is_part = true };
    part.width = fmax(1., ceil((region->x + region->width) / whole->scale - slack) - part.x);
    part.height = fmax(1., ceil((region->y + region->height) / whole->scale - slack) - part.y);
    double fitting = fitting_scale(&part, PICTURE_PATCHES);
    part.scale = region->zoom > 0. ? fmin(region->zoom * whole->scale, fitting) :
        fmax(fmin(1., fitting), fmin(ZOOM * whole->scale, fitting_scale(&part, ZOOM_PATCHES)));
    return part;
}

/* For the end of animations, and for windows out of sight to draw again */
static bool wait_for_rest(struct connection* connection, const char* kind, const char* name, bool has_acted, char** error){
    if(has_acted) sleep_msec(SETTLE_INTERVAL);
    double end = now_seconds() + SETTLE_LIMIT / 1000.;
    struct json_object* rest;
    while(command(connection, 3, (const char*[]){ kind, name, "rest" }, &rest, error)){
        int missing = SETTLE_INTERVAL - json_object_get_int(rest);
        json_object_put(rest);
        if(missing <= 0 || now_seconds() > end) return true;
        sleep_msec(missing);
    }
    return false;
}

/* kind: window or output. Without frame it is all of it, in full size */
static struct picture take_picture(struct connection* connection, const char* kind, const char* name, const struct frame* frame, char** error){
    struct picture picture = { 0 };
    char* path, numbers[6][32];
    if(asprintf(&path, "%s/newm-picture-XXXXXX", get_runtime_dir()) < 0) die("Out of memory");
    int fd = mkostemp(path, O_CLOEXEC);
    const char* words[10] = { kind, name, "capture", path };
    size_t n_words = 4;
    if(frame){
        /* Popups may stick out of a window, all of it is more than its size */
        const double longest = frame->is_part ? 0. : round(frame->scale * fmax(frame->width, frame->height));
        const double values[] = { longest, frame->x, frame->y, frame->width, frame->height, frame->scale };
        for(size_t i=0; i<(frame->is_part ? 6 : 1); i++){
            snprintf(numbers[i], sizeof(numbers[i]), "%.9f", values[i]);
            words[n_words++] = numbers[i];
        }
    }

    struct json_object* size = NULL;
    if(fd < 0) *error = strdup("Could not create a file in $XDG_RUNTIME_DIR");
    else if(command(connection, n_words, words, &size, error)){
        if(sscanf(json_object_get_string(size), "%dx%d", &picture.width, &picture.height) != 2 || !(picture.file = fdopen(fd, "r"))) die("Could not read the picture");
    }else close(fd);
    json_object_put(size);
    if(fd >= 0) unlink(path);
    free(path);
    return picture;
}

/*
 * What has changed since the last picture. Only hashes of it are kept, as it is several MB
 */
static struct sight seen; // Without pictures

static void discard_pictures(struct sight* sight){
    for(size_t i=0; i<sight->n_pictures; i++) if(sight->pictures[i].file) fclose(sight->pictures[i].file);
    free(sight->patches);
    *sight = (struct sight){ 0 };
}

static void read_patches(struct sight* sight){
    struct picture* picture = &sight->pictures[0];
    sight->columns = count_patches(picture->width);
    sight->rows = count_patches(picture->height);
    sight->patches = calloc((size_t)sight->columns * sight->rows, sizeof(uint64_t));
    uint32_t* row = malloc(picture->width * sizeof(uint32_t));
    if(!sight->patches || !row) die("Out of memory");
    for(int y=0; y<picture->height; y++){
        if(fread(row, sizeof(uint32_t), picture->width, picture->file) != (size_t)picture->width) die("Could not read the picture");
        uint64_t* patches = sight->patches + y / PATCH * sight->columns;
        for(int x=0; x<picture->width; x++) patches[x / PATCH] = (patches[x / PATCH] ^ row[x]) * 0x100000001b3; // FNV-1a, by pixel
    }
    free(row);
    rewind(picture->file);
}

static struct box unite(struct box a, struct box b){
    return (struct box){ min(a.left, b.left), min(a.top, b.top), max(a.right, b.right), max(a.bottom, b.bottom) };
}

static int get_area(struct box box){
    return (box.right - box.left) * (box.bottom - box.top);
}

/* None of the boxes overlap afterwards. Returns how many there are */
static size_t add_box(struct box boxes[CHANGE_PARTS], size_t n, struct box added){
    for(size_t i=0; i<n;){
        if(added.left >= boxes[i].right || boxes[i].left >= added.right || added.top >= boxes[i].bottom || boxes[i].top >= added.bottom){
            i++;
            continue;
        }
        added = unite(added, boxes[i]);
        boxes[i] = boxes[--n];
        i = 0;
    }
    if(n < CHANGE_PARTS){
        boxes[n] = added;
        return n + 1;
    }
    size_t nearest = 0;
    for(size_t i=1; i<n; i++){
        if(get_area(unite(added, boxes[i])) - get_area(boxes[i]) < get_area(unite(added, boxes[nearest])) - get_area(boxes[nearest])) nearest = i;
    }
    added = unite(added, boxes[nearest]);
    boxes[nearest] = boxes[--n];
    return add_box(boxes, n, added);
}

/* Which patches are different from those seen, with the margin */
static size_t find_changes(const struct sight* sight, struct box boxes[CHANGE_PARTS]){
    size_t n = 0;
    for(int row=0; row<sight->rows; row++) for(int column=0; column<sight->columns; column++){
        size_t i = (size_t)row * sight->columns + column;
        if(sight->patches[i] == seen.patches[i]) continue;
        n = add_box(boxes, n, (struct box){ max(0, column - CHANGE_MARGIN), max(0, row - CHANGE_MARGIN),
            min(sight->columns, column + CHANGE_MARGIN + 1), min(sight->rows, row + CHANGE_MARGIN + 1) });
    }
    return n;
}

static void fail_png(png_structp png, png_const_charp message){
    die("Could not write the picture: %s", message);
}

/* Closes the picture. Without alpha it is on black, as nobody knows what a model takes for the background */
static void write_png(struct picture* picture, bool alpha, png_rw_ptr write, void* target){
    png_structp png = png_create_write_struct(PNG_LIBPNG_VER_STRING, NULL, fail_png, NULL);
    png_infop info = png ? png_create_info_struct(png) : NULL;
    size_t stride = 4 * (size_t)picture->width;
    unsigned char* row = malloc(stride);
    if(!info || !row) die("Out of memory");
    png_set_write_fn(png, target, write, NULL);
    /* As small as with the default ones, several times as fast */
    png_set_compression_level(png, 2);
    png_set_filter(png, PNG_FILTER_TYPE_BASE, PNG_FILTER_UP);
    png_set_IHDR(png, info, picture->width, picture->height, 8, alpha ? PNG_COLOR_TYPE_RGB_ALPHA : PNG_COLOR_TYPE_RGB,
        PNG_INTERLACE_NONE, PNG_COMPRESSION_TYPE_DEFAULT, PNG_FILTER_TYPE_DEFAULT);
    png_write_info(png, info);
    png_set_bgr(png);
    if(!alpha) png_set_filler(png, 0, PNG_FILLER_AFTER);
    for(int y=0; y<picture->height; y++){
        if(fread(row, stride, 1, picture->file) != 1) die("Could not read the picture");
        for(unsigned char* pixel=row; alpha && pixel<row + stride; pixel+=4){
            if(pixel[3] == 0 || pixel[3] == 255) continue;
            for(int i=0; i<3; i++) pixel[i] = pixel[i] >= pixel[3] ? 255 : (pixel[i] * 255 + pixel[3] / 2) / pixel[3];
        }
        png_write_row(png, row);
    }
    png_write_end(png, info);
    png_destroy_write_struct(&png, &info);
    free(row);
    fclose(picture->file);
    picture->file = NULL;
}

static void write_to_file(png_structp png, png_bytep bytes, size_t n){
    if(fwrite(bytes, 1, n, png_get_io_ptr(png)) != n) png_error(png, strerror(errno));
}

struct base64 {
    unsigned char pending[3 * 1024];
    size_t n;
};

static void flush_base64(struct base64* base64){
    static const char digits[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    const unsigned char* bytes = base64->pending;
    char encoded[sizeof(base64->pending) / 3 * 4], *at = encoded;
    for(size_t i=0; i<base64->n; i+=3){
        uint32_t group = bytes[i] << 16 | (i + 1 < base64->n ? bytes[i + 1] << 8 : 0) | (i + 2 < base64->n ? bytes[i + 2] : 0);
        *at++ = digits[group >> 18];
        *at++ = digits[group >> 12 & 63];
        *at++ = i + 1 < base64->n ? digits[group >> 6 & 63] : '=';
        *at++ = i + 2 < base64->n ? digits[group & 63] : '=';
    }
    fwrite(encoded, 1, at - encoded, stdout);
    base64->n = 0;
}

static void write_as_base64(png_structp png, png_bytep bytes, size_t n){
    struct base64* base64 = png_get_io_ptr(png);
    while(n > 0){
        size_t part = sizeof(base64->pending) - base64->n < n ? sizeof(base64->pending) - base64->n : n;
        memcpy(base64->pending + base64->n, bytes, part);
        base64->n += part;
        bytes += part;
        n -= part;
        if(base64->n == sizeof(base64->pending)) flush_base64(base64);
    }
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

static bool subscribe(struct connection* connection, const char* event, char** error){
    struct json_object* events = json_object_new_array();
    json_object_array_add(events, json_object_new_string(event));
    return ask(connection, "subscribe", events, NULL, error);
}

/* The next window, or program, with one of these changes. NULL if there is none in time */
static struct json_object* next_change(struct connection* connection, const char* changes, double end){
    struct json_object *changed = NULL, *event;
    for(double left; !changed && (left = end - now_seconds()) > 1e-3;){
        set_timeout(connection->fd, left);
        if(!(event = receive(connection))) break;
        if(strstr(changes, text(event, "change"))) changed = json_object_get(get(event, "data"));
        json_object_put(event);
    }
    set_timeout(connection->fd, TIMEOUT_SECONDS);
    return changed;
}

static void allow_agents(struct connection* connection){
    char* error = NULL;
    char* password = getpass("Password: "); // Of the terminal, or else a line of the standard input
    if(!password || !*password) die("Expected the password");
    bool success = subscribe(connection, "agents", &error) && COMMAND(connection, &error, "allow-agents", password);
    explicit_bzero(password, strlen(password));
    if(!success) die("%s", error);
    struct json_object* outcome = next_change(connection, "on refused", now_seconds() + PASSWORD_SECONDS);
    if(!outcome) die("There is no answer");
    json_object_put(outcome);
    if(!is_allowed(connection)) die("The password has been refused");
}

int agent_switch(const char* path, const char* word){
    bool status = !strcmp(word, "status"), toggle = !strcmp(word, "toggle"), on = !strcmp(word, "on");
    if(!status && !toggle && !on && strcmp(word, "off")) die("Expected on, off, toggle or status");
    struct connection connection = open_connection(path);
    bool allowed = is_allowed(&connection), wanted = toggle ? !allowed : on;
    char* error = NULL;
    if(!status && wanted && !allowed) allow_agents(&connection);
    if(!status && !wanted && !COMMAND(&connection, &error, "refuse-agents")) die("%s", error);
    puts(is_allowed(&connection) ? "on" : "off");
    close_connection(&connection);
    return EXIT_SUCCESS;
}

static bool are_at_same_places(struct json_object* windows, struct json_object* others){
    size_t n = json_object_array_length(windows);
    if(json_object_array_length(others) != n) return false;
    for(size_t i=0; i<n; i++){
        if(!json_object_equal(get(json_object_array_get_idx(windows, i), "rect"), get(json_object_array_get_idx(others, i), "rect"))) return false;
    }
    return true;
}

/* As soon as they do not move any more. Borders and videos may go on */
static struct json_object* query_placed_windows(struct connection* connection, char** error){
    double end = now_seconds() + SETTLE_LIMIT / 1000.;
    struct json_object* windows = query(connection, "windows", error);
    for(bool moving = true; windows && moving && now_seconds() < end;){
        sleep_msec(SETTLE_INTERVAL);
        struct json_object* now = query(connection, "windows", error);
        moving = now && !are_at_same_places(windows, now);
        json_object_put(windows);
        windows = now;
    }
    return windows;
}

/* Takes over window. An event does not know where it is in the end */
static struct json_object* look_again(struct connection* connection, struct json_object* window, char** error){
    struct json_object* windows = window ? query_placed_windows(connection, error) : NULL;
    struct json_object* found = windows ? json_object_get(find_window(windows, json_object_get_int64(get(window, "id")))) : NULL;
    json_object_put(windows);
    if(!found) return window;
    json_object_put(window);
    return found;
}

static bool matches(struct json_object* window, const char* part, int64_t id){
    return (!id || json_object_get_int64(get(window, "id")) == id) && (contains(window, "title", part) || contains(window, "app_id", part));
}

/* id: 0 for any. NULL without error if there is none in time */
static struct json_object* wait_for_window(struct connection* connection, const char* part, int64_t id, double seconds, char** error){
    double end = now_seconds() + seconds;
    struct json_object* windows = subscribe(connection, "window", error) ? query(connection, "windows", error) : NULL;
    if(!windows) return NULL;
    struct json_object* found = NULL;
    for(size_t i=0; !found && i<json_object_array_length(windows); i++){
        struct json_object* window = json_object_array_get_idx(windows, i);
        if(matches(window, part, id)) found = json_object_get(window);
    }
    json_object_put(windows);
    if(found) return found;
    while((found = next_change(connection, "new title", end)) && !matches(found, part, id)) json_object_put(found);
    return look_again(connection, found, error);
}

static struct json_object* open_program(struct connection* connection, const char* program, double seconds, char** error){
    struct json_object* answer = NULL, *changed;
    if(!subscribe(connection, "window", error) || !subscribe(connection, "program", error) ||
        !command(connection, 2, (const char*[]){ "spawn", program }, &answer, error)) return NULL;
    int pid = json_object_get_int(answer), status = -1;
    json_object_put(answer);

    /* One which has used a running instance is gone before there is a window */
    double end = now_seconds() + seconds;
    while(status <= 0 && (changed = next_change(connection, "new ended", end))){
        if(!get(changed, "status")) return look_again(connection, changed, error);
        if(json_object_get_int(get(changed, "pid")) == pid) status = json_object_get_int(get(changed, "status"));
        json_object_put(changed);
    }
    int length = status == NOT_FOUND ? asprintf(error, "There is no such command. That of an application in the launcher is the Exec of its .desktop file") :
        status > 0 ? asprintf(error, "The command has failed with status %d, and there is no new window", status) :
        status == 0 ? asprintf(error, "There is no new window. It might have used an existing one, see 'windows'") :
        asprintf(error, "The command is still running, but there is no new window yet");
    if(length < 0) die("Out of memory");
    return NULL;
}

/* Slowly, as programs decide by distance and time whether it is a drag */
static bool drag(struct connection* connection, const char* kind, const char* name, const double from[2], const double to[2], char** error){
    char x[32], y[32];
    for(int i=0; i<=DRAG_STEPS; i++){
        snprintf(x, sizeof(x), "%.2f", from[0] + (to[0] - from[0]) * i / DRAG_STEPS);
        snprintf(y, sizeof(y), "%.2f", from[1] + (to[1] - from[1]) * i / DRAG_STEPS);
        if(!COMMAND(connection, error, kind, name, i ? "hover" : "press", x, y)){
            char* ignored = NULL;
            if(i) COMMAND(connection, &ignored, kind, name, "release", x, y);
            free(ignored);
            return false;
        }
        sleep_msec(DRAG_INTERVAL);
    }
    return COMMAND(connection, error, kind, name, "release", x, y);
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
    bool of_window = target && strncmp(target, "output:", 7);
    const char* kind = of_window ? "window" : "output", *name = !target ? "active" : of_window ? target : target + 7;
    struct picture picture = { 0 };
    if(wait_for_rest(connection, kind, name, true, &error)) picture = take_picture(connection, kind, name, NULL, &error);
    if(!picture.file) die("%s", error);
    FILE* file = !strcmp(path, "-") ? stdout : fopen(path, "we");
    if(!file) die("Could not open %s: %m", path);
    write_png(&picture, of_window, write_to_file, file);
    if(fclose(file)) die("Could not write %s: %m", path);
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
        if(!drag(connection, "window", argv[1], from, to, &error)) die("%s", error);
        return EXIT_SUCCESS;
    }else if(!strcmp(argv[0], "open") && argc > 1){
        char* program = join(argc - 1, argv + 1);
        window = open_program(connection, program, WAIT_SECONDS, &error);
        free(program);
    }else if(!strcmp(argv[0], "wait") && (argc == 2 || argc == 3)){
        window = wait_for_window(connection, argv[1], 0, argc > 2 ? parse_number(argv[2]) : WAIT_SECONDS, &error);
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

/* A part of the first tool, as not every client passes instructions on */
#define GUIDE \
    "Windows are tiles on an endless wall, the screen shows a part of it. There are two ways to use them. Like a person: 'screenshot' shows the screen, " \
    "'click', 'scroll' and 'drag' are at the pixels of that picture, 'type' and 'key' go to what has the focus, and shortcuts of the desktop work, see 'state' with binds. " \
    "Or with the id of a window: This works even if it is not visible, and the pixels are those of the screenshot of that window. " \
    "Prefer the keyboard where it is quicker. Pass screenshot: true to see the result of an action right away, or changes: true for only the parts which are different then, much smaller pictures. If you know already what to do next, pass all of it to 'steps' at once. " \
    "After what takes a moment, e.g. loading a page, 'wait' with change: true. If a picture shows that the program is still busy, wait a second or two and look again. 'Sent' only means that the input has arrived: Look at the result before you tell that something is done. " \
    "What has the keyboard is told whenever it is something else than before. " \
    "Lists are in TOON: The header has the number of rows and the names of the columns. " \
    "The desktop belongs to a person who may be using it at the same time: Leave windows alone which are not part of the task, and do not close what you have not opened."

static double acted_at; // When a tool which changes something has been called last

struct call {
    const char* path; // Of the socket
    struct connection* connection;
    struct json_object* arguments;
    struct json_object* content;
    char* error;
    struct sight sight; // Its pictures belong where PICTURE is
    const char* kind; // What it is about: window or output
    char target[64]; // Its id, or the name of the output
    struct frame frame; // What the coordinates are about
};
#define PICTURE "\"data\":\"" // There are no plain quotes in texts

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

/* Also about the keyboard if something else has it than the last time, which might not be expected. outcome: Possibly NULL */
static void add_outcome(struct call* call, const char* outcome){
    static char* told;
    char* focus = get_focus(call->connection), *value;
    bool is_new = !told || strcmp(focus, told);
    if(asprintf(&value, "%s%s%s", outcome ? outcome : "", outcome && is_new ? ". " : "", is_new ? focus : "") < 0) die("Out of memory");
    if(*value) add_text(call, value);
    free(value);
    free(told);
    told = focus;
}

static void add_data(struct call* call, struct json_object* value){
    char* toon = to_toon(value);
    add_text(call, toon);
    free(toon);
}

static bool add_sight(struct call* call, struct sight sight){
    if(!sight.n_pictures && !sight.is_same) return false;
    call->sight = sight;
    if(sight.is_same) add_text(call, "Nothing has changed since the last picture");
    for(size_t i=0; i<sight.n_pictures; i++){
        struct json_object* item = json_object_new_object();
        json_object_object_add(item, "type", json_object_new_string("image"));
        json_object_object_add(item, "data", json_object_new_string(""));
        json_object_object_add(item, "mimeType", json_object_new_string("image/png"));
        json_object_array_add(call->content, item);
    }
    return true;
}

static double number_of(struct call* call, const char* key, double fallback){
    struct json_object* value = get(call->arguments, key);
    return value ? json_object_get_double(value) : fallback;
}

static const char* string_of(struct call* call, const char* key){
    return json_object_get_string(get(call->arguments, key));
}

/* Coordinates of the picture -> window */
static double get_x(struct call* call, const char* key){
    return call->frame.x + number_of(call, key, 0.) / call->frame.scale;
}

static double get_y(struct call* call, const char* key){
    return call->frame.y + number_of(call, key, 0.) / call->frame.scale;
}

static void get_place(struct call* call, char x[static 32], char y[static 32]){
    snprintf(x, 32, "%.2f", get_x(call, "x"));
    snprintf(y, 32, "%.2f", get_y(call, "y"));
}

/* Without a window it is about the screen as it is */
static bool aim(struct call* call){
    struct json_object* window = get(call->arguments, "window");
    const char* output = string_of(call, "output");
    if(window && output){
        call->error = strdup("Expected either window or output, or none of them for the screen as it is");
        return false;
    }
    call->kind = window ? "window" : "output";
    snprintf(call->target, sizeof(call->target), "%s", window ? json_object_get_string(window) : output ? output : "active");
    return true;
}

static bool aim_at_picture(struct call* call){
    if(!aim(call) || !measure(call->connection, call->kind, call->target, &call->frame, &call->error)) return false;
    struct json_object* region = get(call->arguments, "region");
    if(!region) return true;
    size_t n = json_object_array_length(region);
    double values[5] = { 0. };
    bool valid = n == 4 || n == 5;
    for(size_t i=0; valid && i<n; i++){
        values[i] = json_object_get_double(json_object_array_get_idx(region, i));
        valid = isfinite(values[i]) && (i < 2 || values[i] > 0.);
    }
    if(valid) call->frame = get_part(&call->frame, &(struct region){ values[0], values[1], values[2], values[3], values[4] });
    else call->error = strdup("region is [x, y, width, height] or [x, y, width, height, zoom]");
    return valid;
}

/* change: focus or close, which has been requested already */
static bool wait_for_target(struct call* call, const char* change){
    double end = now_seconds() + REACTION_SECONDS;
    int64_t id = json_object_get_int64(get(call->arguments, "window"));
    struct json_object* windows = query(call->connection, "windows", &call->error), *window;
    if(!windows) return false;
    window = find_window(windows, id);
    bool done = strcmp(change, "close") ? json_object_get_boolean(get(window, "focused")) : !window;
    json_object_put(windows);
    while(!done && (window = next_change(call->connection, change, end))){
        done = json_object_get_int64(get(window, "id")) == id;
        json_object_put(window);
    }
    return done;
}

static bool focus_target(struct call* call){
    if(!subscribe(call->connection, "window", &call->error) || !COMMAND(call->connection, &call->error, "window", call->target, "focus")) return false;
    if(wait_for_target(call, "focus")) return true;
    if(call->error) return false;
    char* focus = get_focus(call->connection);
    if(asprintf(&call->error, "The window does not take the focus. %s", focus) < 0) die("Out of memory");
    free(focus);
    return false;
}

/* Replaces the picture by those of the parts, unless they are most of it */
static bool look_closer(struct call* call, const char* kind, const char* name, const struct frame* whole, const struct box* boxes, size_t n, struct sight* sight){
    int patches = 0;
    for(size_t i=0; i<n; i++) patches += get_area(boxes[i]);
    if(patches > CHANGE_LIMIT * sight->columns * sight->rows) return true;

    fclose(sight->pictures[0].file);
    sight->n_pictures = 0;
    for(size_t i=0; i<n; i++){
        struct region region = { boxes[i].left * PATCH, boxes[i].top * PATCH, (boxes[i].right - boxes[i].left) * PATCH, (boxes[i].bottom - boxes[i].top) * PATCH, 1. };
        struct frame part = get_part(whole, &region);
        /* Up to the full size, there is nothing more to be seen beyond */
        region.zoom = fmax(1., floor(100. * fmin(1., fitting_scale(&part, ZOOM_PATCHES / n)) / whole->scale) / 100.);
        part = get_part(whole, &region);
        sight->pictures[i] = take_picture(call->connection, kind, name, &part, &call->error);
        if(!sight->pictures[i].file) return false;
        sight->regions[i] = region;
        sight->n_pictures = sight->n_regions = i + 1;
    }
    return true;
}

/* What is different from the last picture, or else all of it */
static struct sight look(struct call* call, const char* kind, const char* name, bool has_acted){
    struct frame whole;
    struct sight sight = { 0 };
    if(!wait_for_rest(call->connection, kind, name, has_acted, &call->error) || !measure(call->connection, kind, name, &whole, &call->error)) return sight;
    sight.pictures[0] = take_picture(call->connection, kind, name, &whole, &call->error);
    if(!sight.pictures[0].file) return sight;
    sight.n_pictures = 1;
    read_patches(&sight);
    snprintf(sight.of, sizeof(sight.of), "%s %s", kind, name);
    if(!json_object_get_boolean(get(call->arguments, "changes")) || strcmp(sight.of, seen.of) ||
            sight.columns != seen.columns || sight.rows != seen.rows) return sight;

    struct box boxes[CHANGE_PARTS];
    size_t n = find_changes(&sight, boxes);
    if(!n){
        discard_pictures(&sight);
        sight.is_same = true;
    }else if(!look_closer(call, kind, name, &whole, boxes, n, &sight)) discard_pictures(&sight);
    return sight;
}

static bool add_sight_of(struct call* call, const char* kind, const char* name, bool has_acted){
    return add_sight(call, look(call, kind, name, has_acted));
}

static bool wants_picture(struct call* call){
    return json_object_get_boolean(get(call->arguments, "screenshot")) || json_object_get_boolean(get(call->arguments, "changes"));
}

/* What most of the tools end with. The text is for the state the picture shows */
static bool finish_with(struct call* call, const char* outcome){
    struct sight sight = { 0 };
    if(wants_picture(call)) sight = look(call, call->kind, call->target, true);
    char* error = call->error;
    call->error = NULL;
    add_outcome(call, outcome);
    if(!add_sight(call, sight) && error) add_text(call, error); // It has been done nevertheless, e.g. closed the window
    free(error);
    return true;
}

static bool finish(struct call* call, bool success){
    return success && finish_with(call, "Done");
}

/* Whether the target has since the last action, and for how many seconds it has not any more */
static bool look_for_change(struct call* call, bool* has_changed, double* still, char** error){
    struct json_object* rest;
    if(!command(call->connection, 3, (const char*[]){ call->kind, call->target, "rest" }, &rest, error)) return false;
    *still = json_object_get_int(rest) / 1000.;
    *has_changed = now_seconds() - *still > acted_at;
    json_object_put(rest);
    return true;
}

/* Programs do not tell whether they could do something with the input. If they show nothing at all they most likely could not */
static bool finish_input(struct call* call, bool success){
    if(!success) return false;
    bool has_changed = wants_picture(call);
    double still, end = now_seconds() + KEY_SECONDS;
    char* gone = NULL; // The input may have closed the window
    while(!has_changed && look_for_change(call, &has_changed, &still, &gone) && !has_changed && now_seconds() < end) sleep_msec(FOCUS_INTERVAL);
    bool is_same = !has_changed && !gone;
    free(gone);
    return finish_with(call, is_same ? "Sent, but nothing has changed there yet" : "Sent");
}

static bool is_set(struct json_object* value){
    return json_object_is_type(value, json_type_array) ? json_object_array_length(value) > 0 : json_object_get_boolean(value);
}

/* As text, a list would not fit into a table */
static struct json_object* join_marks(struct json_object* marks){
    struct json_object* joined = json_object_new_string("");
    for(size_t i=0; marks && i<json_object_array_length(marks); i++){
        char* text;
        if(asprintf(&text, "%s%s%s", json_object_get_string(joined), i ? " " : "", json_object_get_string(json_object_array_get_idx(marks, i))) < 0) die("Out of memory");
        json_object_set_string(joined, text);
        free(text);
    }
    return joined;
}

static const char* const rare_keys[] = { "marks", "hidden", "scratchpad", "pinned", "block", "block_name" };
#define N_RARE_KEYS (sizeof(rare_keys) / sizeof(rare_keys[0]))

static struct json_object* summarize_window(struct json_object* window, const bool is_told[N_RARE_KEYS]){
    struct json_object* summary = json_object_new_object();
    static const char* const keys[] = { "id", "title", "app_id", "pid", "size", "rect", "focused", "fullscreen", "floating", "workspace", "i", "j", "w", "h" };
    for(size_t i=0; i<sizeof(keys) / sizeof(keys[0]); i++) if(get(window, keys[i])) json_object_object_add(summary, keys[i], json_object_get(get(window, keys[i])));
    for(size_t i=0; i<N_RARE_KEYS; i++){
        struct json_object* value = get(window, rare_keys[i]);
        if(is_told[i]) json_object_object_add(summary, rare_keys[i], strcmp(rare_keys[i], "marks") ? json_object_get(value) : join_marks(value));
    }
    json_object_object_add(summary, "visible", json_object_new_boolean(is_set(get(window, "outputs"))));
    return summary;
}

/* Takes over windows, or layers. What is rarely set is only told if it is for one of them, but then for all: As a table */
static bool add_windows(struct call* call, struct json_object* windows){
    if(!windows) return false;

    size_t n = json_object_array_length(windows);
    bool is_told[N_RARE_KEYS] = { 0 };
    for(size_t i=0; i<n; i++) for(size_t k=0; k<N_RARE_KEYS; k++) is_told[k] |= is_set(get(json_object_array_get_idx(windows, i), rare_keys[k]));
    struct json_object* summaries = json_object_new_array();
    for(size_t i=0; i<n; i++) json_object_array_add(summaries, summarize_window(json_object_array_get_idx(windows, i), is_told));
    add_data(call, summaries);
    json_object_put(summaries);
    json_object_put(windows);
    return true;
}

static bool run_windows(struct call* call){
    return add_windows(call, query(call->connection, "windows", &call->error));
}

static bool run_screenshot(struct call* call){
    struct sight sight = { 0 };
    if(!get(call->arguments, "region")){
        if(aim(call)) sight = look(call, call->kind, call->target, false);
    }else if(wants_picture(call)){
        call->error = strdup("Expected either region or changes");
    }else if(aim_at_picture(call) && wait_for_rest(call->connection, call->kind, call->target, false, &call->error)){
        sight.pictures[0] = take_picture(call->connection, call->kind, call->target, &call->frame, &call->error);
        sight.n_pictures = sight.pictures[0].file != NULL;
    }
    if(sight.n_pictures || sight.is_same) add_outcome(call, NULL);
    return add_sight(call, sight);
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
    bool success = add_sight_of(call, "output", "active", !already) && run_windows(call);
    char* ignored = NULL;
    if(!already) COMMAND(call->connection, &ignored, "toggle_overview");
    free(ignored);
    return success;
}

static bool add_window(struct call* call, struct json_object* window){
    char id[32];
    snprintf(id, sizeof(id), "%s", text(window, "id"));
    struct json_object* windows = json_object_new_array();
    json_object_array_add(windows, window);
    add_windows(call, windows);
    return !wants_picture(call) || add_sight_of(call, "window", id, true);
}

static double seconds_of(struct call* call){
    return fmax(0., fmin(MAX_WAIT_SECONDS, number_of(call, "seconds", WAIT_SECONDS)));
}

/* What launchers list. Returns the path of its .desktop file */
static char* find_application(const char* name, char** error){
    char*** groups = g_desktop_app_info_search(name), *path = NULL, *names;
    size_t n = 0, size;
    FILE* stream = open_memstream(&names, &size);
    if(!stream) die("Out of memory");
    bool is_exact = false;
    for(char** id=groups[0]; id && *id && !is_exact; id++){ // The best matches
        GDesktopAppInfo* application = g_desktop_app_info_new(*id);
        if(!application) continue;
        const char* found = g_app_info_get_name(G_APP_INFO(application));
        is_exact = !strcasecmp(found, name);
        fprintf(stream, "%s%s", n++ ? ", " : "", found);
        free(path);
        path = strdup(g_desktop_app_info_get_filename(application));
        g_object_unref(application);
    }
    fclose(stream);
    for(char*** group=groups; *group; group++) g_strfreev(*group);
    g_free(groups);

    if(n != 1 && !is_exact){
        free(path);
        path = NULL;
        if((n ? asprintf(error, "There are several: %s", names) : asprintf(error, "There is no application %s", name)) < 0) die("Out of memory");
    }
    free(names);
    return path;
}

static bool run_open(struct call* call){
    char* path = find_application(string_of(call, "application"), &call->error);
    if(!path) return false;
    const char* file = string_of(call, "file");
    char* quoted_path = g_shell_quote(path), *quoted_file = file ? g_shell_quote(file) : g_strdup(""), *launch;
    if(asprintf(&launch, "exec gio launch -- %s %s", quoted_path, quoted_file) < 0) die("Out of memory");
    struct json_object* window = open_program(call->connection, launch, seconds_of(call), &call->error);
    free(launch);
    g_free(quoted_file);
    g_free(quoted_path);
    free(path);
    return window && add_window(call, window);
}

/* Counts from the last action on, as it is possibly over already */
static bool wait_for_change(struct call* call){
    double end = now_seconds() + seconds_of(call), still;
    bool has_changed;
    while(look_for_change(call, &has_changed, &still, &call->error)){
        bool is_over = now_seconds() >= end;
        if(has_changed && still >= STILL_SECONDS) return finish_with(call, "It has changed");
        if(is_over && has_changed) return finish_with(call, "It has changed, and still does");
        if(is_over){
            call->error = strdup("Nothing has changed since the last action");
            return false;
        }
        sleep_msec(LOOK_INTERVAL);
    }
    return false;
}

static bool run_wait(struct call* call){
    if(json_object_get_boolean(get(call->arguments, "change"))){
        if(!get(call->arguments, "text")) return aim(call) && wait_for_change(call);
        call->error = strdup("Expected either text or change");
        return false;
    }
    if(!get(call->arguments, "text")){
        sleep_msec(seconds_of(call) * 1000);
        return finish(call, aim(call));
    }
    int64_t id = json_object_get_int64(get(call->arguments, "window"));
    struct json_object* window = wait_for_window(call->connection, string_of(call, "text"), id, seconds_of(call), &call->error);
    if(window) return add_window(call, window);
    if(!call->error) call->error = strdup("There is still no such window");
    return false;
}

static bool run_click(struct call* call){
    if(!aim_at_picture(call)) return false;
    char x[32], y[32], count[16];
    const char* button = string_of(call, "button"), *keys = string_of(call, "keys");
    get_place(call, x, y);
    snprintf(count, sizeof(count), "%d", (int)number_of(call, "count", 1.));
    const char* words[] = { call->kind, call->target, "click", x, y, button ? button : "left", count, keys };
    return finish_input(call, command(call->connection, keys ? 8 : 7, words, NULL, &call->error));
}

static bool run_hover(struct call* call){
    if(!aim_at_picture(call)) return false;
    char x[32], y[32];
    get_place(call, x, y);
    return finish_input(call, COMMAND(call->connection, &call->error, call->kind, call->target, "hover", x, y));
}

static bool run_scroll(struct call* call){
    if(!aim_at_picture(call)) return false;
    char x[32], y[32], down[32], right[32];
    get_place(call, x, y);
    snprintf(down, sizeof(down), "%.2f", number_of(call, "down", 0.));
    snprintf(right, sizeof(right), "%.2f", number_of(call, "right", 0.));
    return finish_input(call, COMMAND(call->connection, &call->error, call->kind, call->target, "scroll", x, y, down, right));
}

static bool run_drag(struct call* call){
    if(!aim_at_picture(call)) return false;
    const double from[] = { get_x(call, "x"), get_y(call, "y") }, to[] = { get_x(call, "to_x"), get_y(call, "to_y") };
    return finish_input(call, drag(call->connection, call->kind, call->target, from, to, &call->error));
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

/* Programs need a moment to open or close something */
static void wait_for_other_focus(struct connection* connection, const char* before, double seconds){
    double end = now_seconds() + seconds;
    for(bool same = true; same && now_seconds() < end;){
        char* focus = get_focus(connection);
        same = !strcmp(focus, before);
        free(focus);
        if(same) sleep_msec(FOCUS_INTERVAL);
    }
}

static bool is_at_layer(const char* focus){
    return strstr(focus, " is at layer ");
}

/* A launcher is gone before there is the window of what it has started, which gets the keyboard */
static void wait_for_launch(struct connection* connection, const char* before){
    wait_for_other_focus(connection, before, BINDING_SECONDS);
    char* between = get_focus(connection);
    if(!is_at_layer(between)) wait_for_other_focus(connection, between, LAUNCH_SECONDS);
    free(between);
}

/* For the window, or as at the keyboard. confirms: Ends with the enter key */
static bool use_keyboard(struct call* call, const char* action, size_t n, const char* const* arguments, bool confirms){
    const char* words[MAX_WORDS + 3] = { "window", call->target, action };
    if(!aim(call)) return false;
    bool of_window = !strcmp(call->kind, "window");
    if(!of_window){
        words[0] = "keyboard";
        words[1] = action;
    }
    size_t n_words = of_window ? 3 : 2;
    memcpy(words + n_words, arguments, n * sizeof(arguments[0]));
    char* before = of_window ? NULL : get_focus(call->connection);
    struct json_object* answer = NULL;
    bool success = command(call->connection, n_words + n, words, &answer, &call->error);
    if(success){
        if(!of_window && confirms && is_at_layer(before)) wait_for_launch(call->connection, before);
        else if(!of_window) wait_for_other_focus(call->connection, before, answer ? BINDING_SECONDS : KEY_SECONDS);
        if(answer) finish_with(call, json_object_get_string(answer));
        else finish_input(call, true);
    }
    json_object_put(answer);
    free(before);
    return success;
}

static bool run_type(struct call* call){
    const char* typed = string_of(call, "text");
    return use_keyboard(call, "type", 1, &typed, *typed && typed[strlen(typed) - 1] == '\n');
}

static bool run_key(struct call* call){
    const char* keys[MAX_WORDS];
    size_t n = 0;
    return collect_words(call, get(call->arguments, "keys"), keys, &n) &&
        use_keyboard(call, "key", n, keys, n > 0 && (!strcasecmp(keys[n - 1], "enter") || !strcasecmp(keys[n - 1], "Return")));
}

/* Whether it is from after the last action, programs need a moment for it */
static bool wait_for_copy(struct call* call, bool* is_new){
    struct json_object* rest;
    while(command(call->connection, 2, (const char*[]){ "clipboard", "rest" }, &rest, &call->error)){
        double now = now_seconds();
        *is_new = now - json_object_get_int(rest) / 1000. > acted_at;
        json_object_put(rest);
        if(*is_new || now > acted_at + COPY_SECONDS) return true;
        sleep_msec(FOCUS_INTERVAL);
    }
    return false;
}

static bool run_clipboard(struct call* call){
    bool is_new;
    if(!wait_for_copy(call, &is_new)) return false;
    char* path;
    if(asprintf(&path, "%s/newm-clipboard-%d", get_runtime_dir(), (int)getpid()) < 0) die("Out of memory");
    unlink(path);
    int fd = mkfifo(path, 0600) ? -1 : open(path, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
    if(fd < 0) call->error = strdup("Could not create a pipe in $XDG_RUNTIME_DIR");
    bool success = fd >= 0 && COMMAND(call->connection, &call->error, "clipboard", path);
    unlink(path);
    free(path);

    char* copied = success ? malloc(MAX_COPIED + 1) : NULL;
    size_t size = 0;
    ssize_t n = 0;
    while(copied && size < MAX_COPIED && poll(&(struct pollfd){ .fd = fd, .events = POLLIN }, 1, COPY_TIMEOUT) > 0 && (n = read(fd, copied + size, MAX_COPIED - size)) > 0) size += n;
    if(fd >= 0) close(fd);
    if(!copied) return false;
    copied[size] = '\0';
    add_text(call, copied);
    if(!is_new) add_text(call, "This had been copied before your last action already");
    free(copied);
    return true;
}

static bool run_window(struct call* call){
    if(!aim(call)) return false;
    const char* action = string_of(call, "action");
    if(strcmp(action, "close")){
        return finish(call, focus_target(call) && (!strcmp(action, "focus") ||
                COMMAND(call->connection, &call->error, "window", call->target, "fullscreen", !strcmp(action, "fullscreen") ? "on" : "off")));
    }
    if(!subscribe(call->connection, "window", &call->error) || !COMMAND(call->connection, &call->error, "window", call->target, "close")) return false;
    bool closed = wait_for_target(call, "close");
    if(call->error) return false;
    add_text(call, closed ? "Done" : "The window is still open, it might be asking something");
    return closed || add_sight_of(call, call->kind, call->target, true);
}

static bool run_arrange(struct call* call){
    struct json_object* places = get(call->arguments, "windows"), *windows = query(call->connection, "windows", &call->error);
    for(size_t i=0; !call->error && i<json_object_array_length(places); i++){
        struct json_object* id = get(json_object_array_get_idx(places, i), "id");
        if(!id || !find_window(windows, json_object_get_int64(id))) call->error = strdup("Each of the windows needs the id of an open one, see 'windows'");
    }
    json_object_put(windows);
    if(call->error || !COMMAND(call->connection, &call->error, "arrange", json_object_to_json_string(places))) return false;
    return add_windows(call, query_placed_windows(call->connection, &call->error));
}

static bool run_state(struct call* call){
    const char* what = string_of(call, "what");
    if(!strcmp(what, "layers")) return add_windows(call, query(call->connection, what, &call->error));
    struct json_object* state = query(call->connection, what, &call->error);
    if(!state) return false;
    add_data(call, state);
    json_object_put(state);
    return true;
}

/* Others run something in a shell, or write files: Whoever lets an agent use windows has not allowed that */
static const char* const agent_actions[] = {
    "move", "move_in_stack", "move_next_view", "move_workspace", "go_to_next_block", "focus_view", "focus_mark", "jump", "basic_move", "basic_scale",
    "toggle_overview", "overview", "move_focused_view", "resize_focused_view", "change_focused_view_workspace", "toggle_focused_view_floating",
    "toggle_fullscreen", "fullscreen", "pin_focused_view", "swallow_focused_view", "close_focused_view", "close_view", "mark", "toggle_mark", "unmark",
    "move_to_scratchpad", "toggle_scratchpad", "group_focused_view", "merge_focused_block", "dissolve_focused_block", "name_block", "color_block",
    "enter_launcher_overlay", "close_launcher", "press_binding", "update_config", "lock", "inhibit_idle",
};

/* Some are also known with - instead of _ */
static bool is_for_agents(const char* name){
    char* plain = strdup(name);
    if(!plain) die("Out of memory");
    for(char* c=plain; *c; c++) if(*c == '-') *c = '_';
    bool found = false;
    for(size_t i=0; !found && i<sizeof(agent_actions) / sizeof(agent_actions[0]); i++) found = !strcmp(agent_actions[i], plain);
    free(plain);
    return found;
}

static bool run_action(struct call* call){
    const char* words[MAX_WORDS] = { string_of(call, "name") };
    if(!is_for_agents(words[0])){
        if(asprintf(&call->error, "There is no action %s for windows or the view", words[0]) < 0) die("Out of memory");
        return false;
    }
    size_t n_words = 1;
    struct json_object* answer = NULL;
    if(!collect_words(call, get(call->arguments, "arguments"), words, &n_words)) return false;
    if(get(call->arguments, "window") && !(aim(call) && focus_target(call))) return false;
    if(!command(call->connection, n_words, words, &answer, &call->error)) return false;
    add_text(call, answer ? json_object_get_string(answer) : "Done");
    json_object_put(answer);
    return !wants_picture(call) || add_sight_of(call, "output", "active", true);
}

static bool run_steps(struct call* call);

#define WINDOW "\"window\": {\"type\": \"integer\", \"description\": \"id of a window or layer\"}"
#define POINT "\"x\": {\"type\": \"number\", \"description\": \"Pixels of the screenshot, from the left\"}, " \
    "\"y\": {\"type\": \"number\", \"description\": \"From the top\"}"
#define OUTPUT "\"output\": {\"type\": \"string\", \"description\": \"Name of a screen, see state with outputs. Leave it out for the one in use\"}"
#define REGION(description) "\"region\": {\"type\": \"array\", \"items\": {\"type\": \"number\"}, \"description\": \"" description "\"}"
#define WHERE WINDOW ", " OUTPUT ", " POINT ", " REGION("If x, y are pixels of a picture of this region: The same numbers")
#define CHANGES "\"changes\": {\"type\": \"boolean\", \"description\": \"Only what is different from the last picture\"}"
#define SCREENSHOT "\"screenshot\": {\"type\": \"boolean\", \"description\": \"Return a picture as well: of the window, or of the screen without window\"}, " CHANGES
#define SCHEMA(properties, required) "{\"type\": \"object\", \"additionalProperties\": false, \"properties\": {" properties "}, \"required\": [" required "]}"
#define SECONDS "\"seconds\": {\"type\": \"number\", \"description\": \"At most, 15 by default\"}"

static const struct tool {
    const char* name;
    const char* description;
    const char* schema;
    bool reads_only;
    bool (*run)(struct call* call);
} tools[] = {
    { "windows", GUIDE " This tool lists all open windows, topmost first: id, title, app, block (group), whether it is visible, focused etc. rect is the place on the "
        "screen in pixels, size the one of the window itself. i, j, w, h are column, row, width and height in tiles "
        "(w and h in pixels if floating). marks are names given to it, hidden ones are in the scratchpad until they are focused, "
        "a pinned one stays at the left or right edge of the screen.", SCHEMA("", ""), true, run_windows },
    { "overview", "Picture of the desktop with all windows zoomed out, and the list of them.", SCHEMA("", ""), true, run_overview },
    { "screenshot", "Picture of a window, even if it is covered or not on the screen. Without window it is the one of the screen, as a person "
        "sees it: Its coordinates are for click etc. without window. output is another screen than the one with the pointer. "
        "region returns a part larger, for small text and icons: Pass it to click etc. as well, together with pixels of that picture. "
        "changes returns pictures of the regions which are different from the last picture of the same window or screen, and tells which. If it is most of it, all of it is returned.",
        SCHEMA(WINDOW ", " OUTPUT ", " REGION("[x, y, width, height] in pixels of the whole picture. A fifth number is how much larger than there, by default as it suits best") ", " CHANGES, ""), true, run_screenshot },
    { "open", "Open an application of the launcher by its name, e.g. Firefox, and wait for its window. Returns the window.",
        SCHEMA("\"application\": {\"type\": \"string\"}, \"file\": {\"type\": \"string\", \"description\": \"Path or URL to open with it\"}, " SECONDS ", " SCREENSHOT, "\"application\""), false, run_open },
    { "wait", "Wait until the title or app_id of a window contains the text, with window only for that one. "
        "Or with change: true until the window, or the screen without window, has changed since your last action and is still again, e.g. a page is loaded. "
        "With neither of them just wait.",
        SCHEMA(WINDOW ", \"text\": {\"type\": \"string\"}, \"change\": {\"type\": \"boolean\"}, " SECONDS ", " SCREENSHOT, ""), true, run_wait },
    { "click", "Click on what is at x, y of the last screenshot: Of the screen without window, or else of that window. This focuses it, "
        "the pointer of the user is not moved.",
        SCHEMA(WHERE ", \"button\": {\"type\": \"string\", \"enum\": [\"left\", \"right\", \"middle\"]}, \"count\": {\"type\": \"integer\", "
            "\"description\": \"2 for a double click, at most 3\"}, \"keys\": {\"type\": \"string\", \"description\": \"Held meanwhile, e.g. ctrl or ctrl+shift\"}, "
            SCREENSHOT, "\"x\", \"y\""), false, run_click },
    { "hover", "Move the pointer there without clicking.", SCHEMA(WHERE ", " SCREENSHOT, "\"x\", \"y\""), false, run_hover },
    { "scroll", "Turn the wheel over a place.", SCHEMA(WHERE ", \"down\": {\"type\": \"number\", \"description\": \"Steps, negative is up. "
            "Three are about a third of a page\"}, \"right\": {\"type\": \"number\"}, " SCREENSHOT, "\"x\", \"y\""), false, run_scroll },
    { "drag", "Press the left button at x, y and release it at to_x, to_y. Without window also from one window to another.",
        SCHEMA(WHERE ", \"to_x\": {\"type\": \"number\"}, \"to_y\": {\"type\": \"number\"}, " SCREENSHOT,
            "\"x\", \"y\", \"to_x\", \"to_y\""), false, run_drag },
    { "type", "Type text as at the keyboard, any Unicode. A line break is the enter key. It goes to what has the focus, or to the window if there is one given.",
        SCHEMA(WINDOW ", \"text\": {\"type\": \"string\"}, " SCREENSHOT, "\"text\""), false, run_type },
    { "key", "Press keys or combinations one after the other, e.g. [\"ctrl+l\"], [\"Tab\", \"Tab\", \"enter\"], [\"ctrl+shift+t\"], [\"F5\"]. "
        "Without window it is like the real keyboard: Shortcuts of the desktop work, as the tool state with binds lists them, e.g. [\"L-space\"] "
        "(the same as [\"super+space\"]), and everything else goes to what has the focus. With window only that one gets them.",
        SCHEMA(WINDOW ", \"keys\": {\"type\": \"array\", \"items\": {\"type\": \"string\"}}, " SCREENSHOT, "\"keys\""), false, run_key },
    { "clipboard", "Read the text which has been copied, e.g. after key [\"ctrl+a\", \"ctrl+c\"]: More exact than reading it from a picture. Tells if it is from before your last action.",
        SCHEMA("", ""), true, run_clipboard },
    { "arrange", "Move and resize any number of windows at once. Those not mentioned stay where they are, windows on the same tile are stacked. "
        "Returns all windows, as empty rows and columns are removed.",
        SCHEMA("\"windows\": {\"type\": \"array\", \"items\": {\"type\": \"object\", \"properties\": {\"id\": {\"type\": \"integer\"}, "
            "\"i\": {\"type\": \"number\", \"description\": \"Column\"}, \"j\": {\"type\": \"number\", \"description\": \"Row\"}, "
            "\"w\": {\"type\": \"number\", \"description\": \"Columns, or pixels if floating\"}, \"h\": {\"type\": \"number\"}, "
            "\"tiled\": {\"type\": \"boolean\"}, \"workspace\": {\"type\": \"integer\"}}, \"required\": [\"id\"]}, "
            "\"description\": \"What is left out does not change\"}", "\"windows\""), false, run_arrange },
    { "state", "What else there is: outputs (screens), workspaces, layers (bars, launchers, notifications; their id can be used as window for "
        "screenshot, click, type etc.), binds (shortcuts of the desktop, and what they do. Press them with key without window, written the same way. L is super, C ctrl, A alt, S shift), inputs, locked.",
        SCHEMA("\"what\": {\"type\": \"string\", \"enum\": [\"outputs\", \"workspaces\", \"layers\", \"binds\", \"inputs\", \"locked\"]}", "\"what\""),
        true, run_state },
    { "window", "Focus (i.e. show it), close, or make it fullscreen.",
        SCHEMA(WINDOW ", \"action\": {\"type\": \"string\", \"enum\": [\"focus\", \"close\", \"fullscreen\", \"leave_fullscreen\"]}, " SCREENSHOT,
            "\"window\", \"action\""), false, run_window },
    { "action", "Anything else newm can do with the window (by default the focused one) or the view, e.g. move_focused_view 1 0 (columns, rows), resize_focused_view 1 0, "
        "toggle_focused_view_floating, pin_focused_view left (or right, once more to undo it), move_to_scratchpad (hide it), mark <name>, "
        "unmark <name>, focus_mark <name>, move 1 0 (focus the next window), basic_scale 1 (zoom out), toggle_overview, group_focused_view, "
        "name-block <name>, update_config (load the configuration again). screenshot is one of the whole screen.",
        SCHEMA(WINDOW ", " SCREENSHOT ", \"name\": {\"type\": \"string\"}, \"arguments\": {\"type\": \"array\", \"items\": {\"type\": [\"string\", \"number\"]}}",
            "\"name\""), false, run_action },
    { "steps", "Call several of these tools one after the other, much quicker than one by one. A step is the name of the tool together with its arguments, e.g. to read a page: "
        "[{\"tool\": \"key\", \"window\": 1, \"keys\": [\"ctrl+l\"]}, {\"tool\": \"type\", \"window\": 1, \"text\": \"example.com\\n\"}, "
        "{\"tool\": \"wait\", \"window\": 1, \"change\": true}, {\"tool\": \"key\", \"window\": 1, \"keys\": [\"ctrl+a\", \"ctrl+c\"]}, {\"tool\": \"clipboard\"}]. "
        "Stops at the first one which fails and tells which. Returns what each of them tells, but only the last picture.",
        SCHEMA("\"steps\": {\"type\": \"array\", \"items\": {\"type\": \"object\", \"properties\": {\"tool\": {\"type\": \"string\"}}, "
            "\"required\": [\"tool\"]}}", "\"steps\""), false, run_steps },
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

static const struct tool* find_tool(const char* name){
    for(size_t i=0; i<N_TOOLS; i++) if(!strcmp(tools[i].name, name)) return &tools[i];
    return NULL;
}

/* content also gets why it has failed */
static bool run_tool(const char* path, const struct tool* tool, struct json_object* arguments, struct json_object* content, struct sight* sight){
    struct json_object* schema = parse_constant(tool->schema);
    struct call call = { .path = path, .arguments = arguments, .content = content, .frame.scale = 1. };
    call.error = check_arguments(arguments, schema);
    bool success = false;
    if(!call.error){
        /* Each time, as newm may have been restarted */
        const char* error;
        struct connection connection = { .fd = connect_to(path, &error) };
        call.connection = &connection;
        if(connection.fd < 0){
            call.error = strdup(error);
        }else{
            if(is_allowed(&connection)){
                if(!tool->reads_only) acted_at = now_seconds();
                success = (*tool->run)(&call);
            }else call.error = strdup("The user has turned this off");
            close_connection(&connection);
        }
    }
    *sight = call.sight;
    if(!success) add_text(&call, call.error ? call.error : "Failed");
    free(call.error);
    json_object_put(schema);
    return success;
}

/* A reply only has those of the last one */
static void drop_sight(struct call* call){
    discard_pictures(&call->sight);
    for(size_t i=json_object_array_length(call->content); i-- > 0;){
        if(!strcmp(text(json_object_array_get_idx(call->content, i), "type"), "image")) json_object_array_del_idx(call->content, i, 1);
    }
}

static bool run_step(struct call* call, size_t number, struct json_object* step){
    const char* name = text(step, "tool");
    const struct tool* tool = find_tool(name);
    if(!tool){
        if(asprintf(&call->error, "There is no tool %s for step %zu", name, number) < 0) die("Out of memory");
        return false;
    }
    struct json_object* arguments = json_object_new_object(), *content = json_object_new_array();
    json_object_object_foreach(step, key, value) if(strcmp(key, "tool")) json_object_object_add(arguments, key, json_object_get(value));
    struct sight sight;
    bool success = run_tool(call->path, tool, arguments, content, &sight);
    for(size_t i=0; i<json_object_array_length(content); i++){
        struct json_object* item = json_object_array_get_idx(content, i);
        if(strcmp(text(item, "type"), "text")) continue;
        char* told;
        if(asprintf(&told, "%zu %s: %s", number, name, text(item, "text")) < 0) die("Out of memory");
        add_text(call, told);
        free(told);
    }
    if(sight.n_pictures || sight.is_same) drop_sight(call);
    if(sight.n_pictures) add_sight(call, sight);
    json_object_put(content);
    json_object_put(arguments);
    return success;
}

static bool run_steps(struct call* call){
    struct json_object* steps = get(call->arguments, "steps");
    size_t n = json_object_array_length(steps);
    for(size_t i=0; i<n; i++){
        if(run_step(call, i + 1, json_object_array_get_idx(steps, i))) continue;
        if(!call->error && asprintf(&call->error, "Step %zu of %zu has failed, there was nothing done after it", i + 1, n) < 0) die("Out of memory");
        return false;
    }
    return true;
}

static struct json_object* call_tool(const char* path, const struct tool* tool, struct json_object* arguments, struct sight* sight){
    struct json_object* none = json_object_new_object(), *content = json_object_new_array();
    bool success = run_tool(path, tool, arguments ? arguments : none, content, sight);
    json_object_put(none);
    for(size_t i=0; i<sight->n_regions; i++){
        const struct region* region = &sight->regions[i];
        char* place;
        if(asprintf(&place, "Picture %zu of %zu is only what has changed, region [%.0f, %.0f, %.0f, %.0f, %.2f]", i + 1, sight->n_regions,
            region->x, region->y, region->width, region->height, region->zoom) < 0) die("Out of memory");
        add_text(&(struct call){ .content = content }, place);
        free(place);
    }

    struct json_object* result = new_result();
    json_object_object_add(result, "content", content);
    json_object_object_add(result, "isError", json_object_new_boolean(!success));
    return result;
}

/* Not at all, there may be tools at any time */
static void add_caching(struct json_object* result){
    json_object_object_add(result, "ttlMs", json_object_new_int(0));
    json_object_object_add(result, "cacheScope", json_object_new_string("public"));
}

/* None as long as the user does not allow it, agents are not even told that there is something to turn on */
static struct json_object* list_tools(bool allowed){
    struct json_object* list = json_object_new_array();
    for(size_t i=0; allowed && i<N_TOOLS; i++){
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
    json_object_object_add(result, "capabilities", parse_constant("{\"tools\": {\"listChanged\": true}}"));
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

/*
 * Telling that there are tools now, or none any more
 */
#define SUBSCRIPTION "io.modelcontextprotocol/subscriptionId"

static struct listener {
    struct connection newm; // Tells about the switch
    bool is_allowed;
    bool is_legacy; // Is told without asking for it
    struct json_object* subscriptions; // Ids of the requests
} listener = { .newm = { .fd = -1 } };

static void notify(const char* method, struct json_object* subscription, const char* notifications){
    struct json_object* message = json_object_new_object(), *params = json_object_new_object();
    json_object_object_add(message, "jsonrpc", json_object_new_string("2.0"));
    json_object_object_add(message, "method", json_object_new_string(method));
    if(subscription){
        struct json_object* meta = json_object_new_object();
        json_object_object_add(meta, SUBSCRIPTION, json_object_get(subscription));
        json_object_object_add(params, "_meta", meta);
    }
    if(notifications) json_object_object_add(params, "notifications", parse_constant(notifications));
    json_object_object_add(message, "params", params);
    puts(json_object_to_json_string_ext(message, JSON_C_TO_STRING_PLAIN | JSON_C_TO_STRING_NOSLASHESCAPE));
    if(fflush(stdout)) die("Could not notify: %m");
    json_object_put(message);
}

static void tell_tools_changed(void){
    if(listener.is_legacy) notify("notifications/tools/list_changed", NULL, NULL);
    for(size_t i=0; i<json_object_array_length(listener.subscriptions); i++){
        notify("notifications/tools/list_changed", json_object_array_get_idx(listener.subscriptions, i), NULL);
    }
}

static void subscribe_client(struct json_object* id, struct json_object* params){
    bool wanted = json_object_get_boolean(get(get(params, "notifications"), "toolsListChanged"));
    notify("notifications/subscriptions/acknowledged", id, wanted ? "{\"toolsListChanged\": true}" : "{}");
    if(wanted) json_object_array_add(listener.subscriptions, json_object_get(id));
}

static void handle_notification(const char* method, struct json_object* params){
    if(!strcmp(method, "notifications/initialized")) listener.is_legacy = true;
    if(strcmp(method, "notifications/cancelled")) return;
    for(size_t i=json_object_array_length(listener.subscriptions); i-- > 0;){
        if(json_object_equal(json_object_array_get_idx(listener.subscriptions, i), get(params, "requestId"))) json_object_array_del_idx(listener.subscriptions, i, 1);
    }
}

/* Again for each request, as newm may have been restarted */
static void listen_to_newm(const char* path){
    const char* reason;
    char* error = NULL;
    if(listener.newm.fd >= 0) return;
    listener.newm.fd = connect_to(path, &reason);
    listener.is_allowed = listener.newm.fd >= 0 && subscribe(&listener.newm, "agents", &error) && is_allowed(&listener.newm);
    free(error);
}

static void handle_switch(void){
    bool was_allowed = listener.is_allowed;
    struct json_object* event = receive(&listener.newm);
    if(!event) close_connection(&listener.newm);
    json_object_put(event);
    listener.is_allowed = event && is_allowed(&listener.newm);
    if(listener.is_allowed != was_allowed) tell_tools_changed();
}

/* Until there is a request */
static void wait_for_input(const char* path){
    struct pollfd fds[] = { { .fd = STDIN_FILENO, .events = POLLIN }, { .events = POLLIN } };
    while(!fds[0].revents){
        fds[1].fd = listener.newm.fd;
        if(poll(fds, 2, -1) < 0 && errno != EINTR) die("Could not wait: %m");
        if(fds[1].revents) handle_switch();
    }
    listen_to_newm(path);
}

/* Returns the result, or else sets error */
static struct json_object* handle(const char* path, const char* method, struct json_object* params, struct json_object** error, struct sight* sight){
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
    if(!strcmp(method, "tools/list")) return list_tools(listener.is_allowed);
    if(!strcmp(method, "tools/call")){
        const char* name = text(params, "name");
        struct json_object* arguments = get(params, "arguments");
        const struct tool* tool = find_tool(name);
        if(tool && (!arguments || json_object_is_type(arguments, json_type_object))) return call_tool(path, tool, arguments, sight);
        *error = new_error(INVALID_PARAMS, tool ? "arguments have to be an object" : "Unknown tool", NULL);
        return NULL;
    }
    *error = new_error(UNKNOWN_METHOD, "Unknown method", NULL);
    return NULL;
}

/* Pictures go straight to the agent, they would be in memory three times as a part of the JSON */
static void send_reply(const char* reply, struct sight* sight){
    for(size_t i=0; i<sight->n_pictures; i++){
        const char* rest = strstr(reply, PICTURE) + strlen(PICTURE);
        fwrite(reply, 1, rest - reply, stdout);
        struct base64 base64 = { .n = 0 };
        write_png(&sight->pictures[i], false, write_as_base64, &base64);
        flush_base64(&base64);
        reply = rest;
    }
    puts(reply);
    if(!sight->patches) return;
    free(seen.patches);
    seen = *sight;
}

int agent_serve_mcp(const char* path){
    listen_to_newm(path);
    listener.subscriptions = json_object_new_array();
    setvbuf(stdin, NULL, _IONBF, 0); // Else poll does not know of lines read already
    char* line = NULL;
    size_t capacity = 0;
    while(wait_for_input(path), getline(&line, &capacity, stdin) > 0){
        struct json_object* message = json_tokener_parse(line);
        struct json_object *id = NULL, *error = NULL, *result = NULL;
        struct sight sight = { 0 };
        const char* method = json_object_is_type(message, json_type_object) ? json_object_get_string(get(message, "method")) : NULL;
        bool has_id = json_object_is_type(message, json_type_object) && json_object_object_get_ex(message, "id", &id);
        if(method && (!has_id || !strcmp(method, "subscriptions/listen"))){
            if(has_id) subscribe_client(id, get(message, "params")); // Is answered when it ends
            else handle_notification(method, get(message, "params"));
            json_object_put(message);
            continue;
        }

        if(method) result = handle(path, method, get(message, "params"), &error, &sight);
        else error = message ? new_error(INVALID_REQUEST, "Invalid request", NULL) : new_error(PARSE_ERROR, "Invalid JSON", NULL);
        struct json_object* reply = json_object_new_object();
        json_object_object_add(reply, "jsonrpc", json_object_new_string("2.0"));
        json_object_object_add(reply, "id", json_object_get(id));
        json_object_object_add(reply, error ? "error" : "result", error ? error : result);
        send_reply(json_object_to_json_string_ext(reply, JSON_C_TO_STRING_PLAIN | JSON_C_TO_STRING_NOSLASHESCAPE), &sight);
        if(fflush(stdout)) die("Could not reply: %m");
        json_object_put(reply);
        json_object_put(message);
    }
    free(line);
    json_object_put(listener.subscriptions);
    if(listener.newm.fd >= 0) close_connection(&listener.newm);
    return EXIT_SUCCESS;
}
