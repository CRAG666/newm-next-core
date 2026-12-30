#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>
#include <wlr/util/log.h>

#include "wm/wm_memory.h"

#include "layout.h"
#include "minmax.h"

#define BACKLIGHT_INTERVAL 33 // ms

/*
 * What a configuration refers to by number. Loading it again results in the same ones, nothing of this is ever closed while
 * running.
 */
struct backlight {
    struct wl_list link;
    int id;
    char* args; // Of brightnessctl
    double dim_factors[2];
    double anim_time;
    struct newm_value* display; // See display()

    bool enabled;
    int max, current, predim, next;
    int from;
    double started;
    struct wl_event_source* timer;
};

/* Shows a percentage on the screen, a program reading it line by line */
struct wob {
    struct wl_list link;
    int id;
    char* command;
    pid_t pid;
    int fd; // -1 if not running
};

/* pactl telling the volume */
struct volume {
    struct wl_list link;
    struct newm_value* display;
    FILE* output;
    struct wl_event_source* source;
};

static struct wl_list backlights = { &backlights, &backlights };
static struct wl_list wobs = { &wobs, &wobs };
static struct wl_list volumes = { &volumes, &volumes };
static int last_id = 0;

/*
 * wob
 */
static void stop_wob(struct wob* wob){
    if(wob->fd < 0) return;
    close(wob->fd);
    wob->fd = -1;
    kill(wob->pid, SIGTERM);
    waitpid(wob->pid, NULL, 0);
}

static void start_wob(struct wob* wob){
    int fds[2];
    if(pipe2(fds, O_CLOEXEC)) return;
    wob->pid = fork();
    if(wob->pid == 0){
        dup2(fds[0], STDIN_FILENO);
        char* command;
        if(asprintf(&command, "exec %s", wob->command) < 0) _exit(127);
        execl("/bin/sh", "/bin/sh", "-c", command, (char*)NULL);
        _exit(127);
    }
    close(fds[0]);
    if(wob->pid < 0){
        close(fds[1]);
        return;
    }
    fcntl(fds[1], F_SETFL, O_NONBLOCK);
    wob->fd = fds[1];
}

/* On what is given by wob_new, or by a function of the configuration */
static void display(struct newm_value* target, double value){
    if(newm_type(target) == NEWM_FUNCTION){
        struct newm_value* argument = newm_number(value);
        newm_unref(newm_call(target, 1, &argument));
        newm_unref(argument);
        return;
    }
    int id = newm_to_number(target, 0.);
    struct wob* wob;
    wl_list_for_each(wob, &wobs, link){
        if(wob->id != id) continue;
        if(wob->fd >= 0 && waitpid(wob->pid, NULL, WNOHANG)){
            close(wob->fd);
            wob->fd = -1;
        }
        if(wob->fd < 0) start_wob(wob);
        if(wob->fd >= 0 && dprintf(wob->fd, "%d\n", (int)round(value * 100.)) < 0) wlr_log_errno(WLR_ERROR, "Could not write to %s", wob->command);
        return;
    }
}

/*
 * Backlight
 */
static FILE* run(const char* command){
    wm_memory_allow_huge_pages(true);
    FILE* output = popen(command, "re");
    wm_memory_allow_huge_pages(false);
    return output;
}

static int brightnessctl(const struct backlight* backlight, char what){
    char* command;
    if(asprintf(&command, "brightnessctl %s %c", backlight->args, what) < 0) abort();
    FILE* output = run(command);
    free(command);
    int value = -1;
    if(!output) return value;
    if(fscanf(output, "%d", &value) != 1) value = -1;
    pclose(output);
    return value;
}

static void set_backlight(struct backlight* backlight, int value){
    if(value == backlight->current) return;
    backlight->current = value;
    char* command;
    if(asprintf(&command, "brightnessctl %s s %d > /dev/null", backlight->args, value) < 0) abort();
    newm_spawn(command);
    free(command);
}

static int handle_backlight(void* data){
    struct backlight* backlight = data;
    double progress = backlight->anim_time > 0. ? (newm_now() - backlight->started) / backlight->anim_time : 1.;
    set_backlight(backlight, progress >= 1. ? backlight->next : (int)round(backlight->from + (backlight->next - backlight->from) * progress));
    if(progress < 1.) wl_event_source_timer_update(backlight->timer, BACKLIGHT_INTERVAL);
    return 0;
}

static void animate_backlight(struct backlight* backlight, int next){
    if(!backlight->enabled || next == backlight->next) return;
    backlight->next = next;
    display(backlight->display, (double)next / backlight->max);
    if(!newm || !newm->loop){
        set_backlight(backlight, next);
        return;
    }
    backlight->from = backlight->current;
    backlight->started = newm_now();
    if(!backlight->timer) backlight->timer = wl_event_loop_add_timer(newm->loop, handle_backlight, backlight);
    wl_event_source_timer_update(backlight->timer, BACKLIGHT_INTERVAL);
}

static void notice_backlight(struct backlight* backlight, const char* event){
    if(!strcmp(event, "sleep")){
        /* If set to zero, systemd resumes with 100% */
        if(backlight->timer) wl_event_source_timer_update(backlight->timer, 0);
        backlight->next = 1;
        if(backlight->enabled) set_backlight(backlight, 1);
    }else if(!strcmp(event, "wakeup") || !strcmp(event, "active")){
        animate_backlight(backlight, backlight->predim);
    }else if(!strcmp(event, "lock") || !strcmp(event, "idle-lock")){
        animate_backlight(backlight, round(backlight->predim * backlight->dim_factors[0]));
    }else if(!strcmp(event, "idle")){
        animate_backlight(backlight, round(backlight->predim * backlight->dim_factors[1]));
    }else if(!strcmp(event, "idle-presuspend")){
        animate_backlight(backlight, 0);
    }
}

static struct backlight* find_backlight(const struct newm_value* id){
    struct backlight* backlight;
    int wanted = newm_to_number(id, 0.);
    wl_list_for_each(backlight, &backlights, link) if(backlight->id == wanted) return backlight;
    return NULL;
}

/*
 * Volume
 */
static void finish_volume(struct volume* volume){
    wl_list_remove(&volume->link);
    wl_event_source_remove(volume->source);
    pclose(volume->output);
    newm_unref(volume->display);
    free(volume);
}

static int handle_volume(int fd, uint32_t mask, void* data){
    struct volume* volume = data;
    char line[256];
    if(fgets(line, sizeof(line), volume->output)){
        char* percent = strchr(line, '%');
        if(percent){
            while(percent > line && percent[-1] >= '0' && percent[-1] <= '9') percent--;
            display(volume->display, atoi(percent) / 100.);
        }
    }
    finish_volume(volume);
    return 0;
}

static void change_volume(int sink, int change, struct newm_value* display){
    char command[256];
    if(newm_type(display) == NEWM_NIL || !newm || !newm->loop){
        snprintf(command, sizeof(command), "pactl set-sink-volume %d %+d%%", sink, change);
        newm_spawn(command);
        return;
    }
    snprintf(command, sizeof(command), "pactl set-sink-volume %d %+d%%; pactl list sinks | grep '^[[:space:]]Volume:' | sed -n %dp", sink, change, sink + 1);
    struct volume* volume = calloc(1, sizeof(struct volume));
    if(!volume) abort();
    volume->display = newm_ref(display);
    volume->output = run(command);
    if(!volume->output){
        newm_unref(volume->display);
        free(volume);
        return;
    }
    volume->source = wl_event_loop_add_fd(newm->loop, fileno(volume->output), WL_EVENT_READABLE, handle_volume, volume);
    wl_list_insert(&volumes, &volume->link);
}

/*
 * Actions
 */
static struct newm_value* backlight_new(size_t argc, struct newm_value* const* argv){
    const struct newm_value* options = argc ? argv[0] : NULL;
    const char* args = newm_to_string(newm_get(options, "args"), "");
    struct backlight* backlight = NULL, *existing;
    wl_list_for_each(existing, &backlights, link) if(!strcmp(existing->args, args)) backlight = existing;
    if(!backlight){
        backlight = calloc(1, sizeof(struct backlight));
        if(!backlight) abort();
        backlight->id = ++last_id;
        backlight->args = strdup(args);
        wl_list_insert(&backlights, &backlight->link);
        backlight->current = brightnessctl(backlight, 'g');
        backlight->max = brightnessctl(backlight, 'm');
        backlight->enabled = backlight->current >= 0 && backlight->max > 0;
        if(!backlight->enabled){
            wlr_log(WLR_INFO, "There is no backlight to be controlled by brightnessctl");
            backlight->current = 0;
            backlight->max = 1;
        }
        backlight->predim = backlight->next = backlight->current;
    }
    const struct newm_value* factors = newm_get(options, "dim_factors");
    backlight->dim_factors[0] = newm_to_number(newm_at(factors, 0), .5);
    backlight->dim_factors[1] = newm_to_number(newm_at(factors, 1), .33);
    backlight->anim_time = newm_to_number(newm_get(options, "anim_time"), .3);
    newm_unref(backlight->display);
    backlight->display = newm_ref(newm_get(options, "display"));
    return newm_number(backlight->id);
}

static struct newm_value* backlight_get(size_t argc, struct newm_value* const* argv){
    const struct backlight* backlight = argc ? find_backlight(argv[0]) : NULL;
    return backlight ? newm_number((double)backlight->predim / backlight->max) : NULL;
}

static struct newm_value* backlight_set(size_t argc, struct newm_value* const* argv){
    struct backlight* backlight = argc > 1 ? find_backlight(argv[0]) : NULL;
    if(!backlight) return NULL;
    backlight->predim = max(0., min(backlight->max, backlight->max * newm_to_number(argv[1], 1.)));
    animate_backlight(backlight, backlight->predim);
    return NULL;
}

static struct newm_value* backlight_callback(size_t argc, struct newm_value* const* argv){
    struct backlight* backlight = argc > 1 ? find_backlight(argv[0]) : NULL;
    if(backlight) notice_backlight(backlight, newm_to_string(argv[1], ""));
    return NULL;
}

static struct newm_value* wob_new(size_t argc, struct newm_value* const* argv){
    const char* command = argc ? newm_to_string(argv[0], "wob") : "wob";
    struct wob* wob;
    wl_list_for_each(wob, &wobs, link) if(!strcmp(wob->command, command)) return newm_number(wob->id);
    wob = calloc(1, sizeof(struct wob));
    if(!wob) abort();
    wob->id = ++last_id;
    wob->command = strdup(command);
    wob->fd = -1;
    wl_list_insert(&wobs, &wob->link);
    return newm_number(wob->id);
}

static struct newm_value* wob_display(size_t argc, struct newm_value* const* argv){
    if(argc > 1) display(argv[0], newm_to_number(argv[1], 0.));
    return NULL;
}

static struct newm_value* pactl_mute(size_t argc, struct newm_value* const* argv){
    char command[64];
    snprintf(command, sizeof(command), "pactl set-sink-mute %d toggle", argc ? (int)newm_to_number(argv[0], 0.) : 0);
    newm_spawn(command);
    if(argc > 1) display(argv[1], 0.);
    return NULL;
}

static struct newm_value* pactl_volume(size_t argc, struct newm_value* const* argv){
    if(argc > 1) change_volume(newm_to_number(argv[0], 0.), newm_to_number(argv[1], 0.), argc > 2 ? argv[2] : NULL);
    return NULL;
}

static const struct {
    const char* name;
    struct newm_value* (*run)(size_t argc, struct newm_value* const* argv);
} helpers[] = {
    { "backlight_new", backlight_new },
    { "backlight_get", backlight_get },
    { "backlight_set", backlight_set },
    { "backlight_callback", backlight_callback },
    { "wob_new", wob_new },
    { "wob_display", wob_display },
    { "pactl_mute", pactl_mute },
    { "pactl_volume", pactl_volume }
};

#define N_HELPERS (sizeof(helpers) / sizeof(helpers[0]))

bool newm_helper_exists(const char* name){
    for(size_t i=0; i<N_HELPERS; i++) if(!strcmp(helpers[i].name, name)) return true;
    return false;
}

struct newm_value* newm_helper_action(const char* name, size_t argc, struct newm_value* const* argv){
    for(size_t i=0; i<N_HELPERS; i++) if(!strcmp(helpers[i].name, name)) return helpers[i].run(argc, argv);
    return NULL;
}

void newm_helpers_finish(void){
    struct volume* volume, *tmp_volume;
    wl_list_for_each_safe(volume, tmp_volume, &volumes, link) finish_volume(volume);
    struct backlight* backlight, *tmp_backlight;
    wl_list_for_each_safe(backlight, tmp_backlight, &backlights, link){
        /* Do not leave it dimmed */
        if(backlight->enabled) set_backlight(backlight, backlight->predim);
        if(backlight->timer) wl_event_source_remove(backlight->timer);
        wl_list_remove(&backlight->link);
        newm_unref(backlight->display);
        free(backlight->args);
        free(backlight);
    }
    struct wob* wob, *tmp_wob;
    wl_list_for_each_safe(wob, tmp_wob, &wobs, link){
        stop_wob(wob);
        wl_list_remove(&wob->link);
        free(wob->command);
        free(wob);
    }
}
