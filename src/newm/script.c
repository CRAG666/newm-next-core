#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/pidfd.h>
#include <sys/wait.h>
#include <unistd.h>
#include <wlr/util/log.h>

#include "wm/wm.h"
#include "wm/wm_ipc.h"

#include "layout.h"
#include "minmax.h"

#define PIPE_SIZE 65536
#define MAX_DELAY 2e9 // ms, for the timer

/*
 * What a configuration is told about, and what it does later on. Nothing of this costs anything as long as it is not used.
 */

/* Either an event or a timer */
struct hook {
    struct wl_list link;
    int id;
    bool loading; // Belongs to a configuration which is possibly not going to be used
    struct newm_value* function;
    char* event; // NULL for a timer
    double seconds;
    bool repeats;
    struct wl_event_source* timer;
};

/* Told as soon as nothing else is going on, whoever is told may do anything */
struct event {
    struct wl_list link;
    const char* name;
    uint64_t view; // Described when it is told, 0 if there is an argument instead
    struct newm_value* argument;
};

/* A program whose output is waited for */
struct job {
    struct wl_list link;
    pid_t pid;
    int output, process;
    struct wl_event_source* output_source, *process_source;
    char* text;
    size_t size;
    struct newm_value* function;
};

static struct wl_list hooks = { &hooks, &hooks };
static struct wl_list events = { &events, &events };
static struct wl_list jobs = { &jobs, &jobs };
static struct wl_event_source* deliver_source;
static bool loading;
static int last_id = 0;

/*
 * Hooks
 */
static void remove_hook(struct hook* hook){
    wl_list_remove(&hook->link);
    if(hook->timer) wl_event_source_remove(hook->timer);
    newm_unref(hook->function);
    free(hook->event);
    free(hook);
}

static void restart_timer(struct hook* hook){
    wl_event_source_timer_update(hook->timer, max(1., min(MAX_DELAY, ceil(hook->seconds * 1000.))));
}

static int handle_timer(void* data){
    struct hook* hook = data;
    struct newm_value* function = newm_ref(hook->function);
    if(hook->repeats) restart_timer(hook);
    else remove_hook(hook);
    newm_unref(newm_call(function, 0, NULL));
    newm_unref(function);
    return 0;
}

void newm_script_start(struct newm_layout* layout){
    struct hook* hook;
    wl_list_for_each(hook, &hooks, link){
        if(hook->event || hook->timer || hook->loading) continue;
        hook->timer = wl_event_loop_add_timer(layout->loop, handle_timer, hook);
        restart_timer(hook);
    }
}

static struct newm_value* add_hook(struct newm_layout* layout, struct newm_value* function, const char* event, double seconds, bool repeats){
    struct hook* hook = calloc(1, sizeof(struct hook));
    if(!hook) abort();
    *hook = (struct hook){ .id = ++last_id, .loading = loading, .function = newm_ref(function),
        .event = event ? strdup(event) : NULL, .seconds = seconds, .repeats = repeats };
    wl_list_insert(hooks.prev, &hook->link);
    if(layout->loop) newm_script_start(layout);
    return newm_number(hook->id);
}

struct newm_value* newm_script_on(struct newm_layout* layout, const char* event, struct newm_value* function){
    return add_hook(layout, function, event, 0., false);
}

struct newm_value* newm_script_after(struct newm_layout* layout, double seconds, bool repeats, struct newm_value* function){
    return add_hook(layout, function, NULL, seconds, repeats);
}

bool newm_script_cancel(int id){
    struct hook* hook;
    wl_list_for_each(hook, &hooks, link){
        if(hook->id != id) continue;
        remove_hook(hook);
        return true;
    }
    return false;
}

void newm_script_load(void){
    loading = true;
}

void newm_script_loaded(struct newm_layout* layout, bool success){
    loading = false;
    struct hook* hook, *tmp;
    wl_list_for_each_safe(hook, tmp, &hooks, link){
        if(hook->loading != success) remove_hook(hook);
        else hook->loading = false;
    }
    if(layout->loop) newm_script_start(layout);
}

/*
 * Events
 */
static bool is_wanted(const char* name){
    const struct hook* hook;
    wl_list_for_each(hook, &hooks, link) if(!hook->loading && hook->event && !strcmp(hook->event, name)) return true;
    return false;
}

static void free_event(struct event* event){
    wl_list_remove(&event->link);
    newm_unref(event->argument);
    free(event);
}

static void deliver(void* data){
    struct newm_layout* layout = data;
    deliver_source = NULL;
    struct wl_list pending;
    wl_list_init(&pending);
    wl_list_insert_list(&pending, &events);
    wl_list_init(&events);

    struct event* event, *tmp;
    wl_list_for_each_safe(event, tmp, &pending, link){
        const struct newm_view* view = event->view ? newm_view_find(layout, event->view) : NULL;
        if(view) event->argument = newm_view_describe(view);
        if(view || !event->view){
            /* They may add and remove others */
            struct newm_value* functions = newm_list();
            const struct hook* hook;
            wl_list_for_each(hook, &hooks, link) if(!hook->loading && hook->event && !strcmp(hook->event, event->name)) newm_list_add(functions, newm_ref(hook->function));
            for(size_t i=0; i<newm_length(functions); i++) newm_unref(newm_call(newm_at(functions, i), event->argument ? 1 : 0, &event->argument));
            newm_unref(functions);
        }
        free_event(event);
    }
}

static void add_event(struct newm_layout* layout, const char* name, uint64_t view, struct newm_value* argument){
    struct event* event = calloc(1, sizeof(struct event));
    if(!event) abort();
    *event = (struct event){ .name = name, .view = view, .argument = argument };
    wl_list_insert(events.prev, &event->link);
    if(!deliver_source) deliver_source = wl_event_loop_add_idle(layout->loop, deliver, layout);
}

void newm_script_tell(struct newm_layout* layout, const char* event, struct newm_value* argument){
    if(is_wanted(event)) add_event(layout, event, 0, argument);
    else newm_unref(argument);
}

void newm_script_tell_view(struct newm_view* view, const char* event){
    if(view->panel != NEWM_PANEL_NONE || newm_view_is_layer(view) || !is_wanted(event)) return;
    add_event(view->layout, event, view->id, NULL);
}

void newm_script_tell_closed(struct newm_view* view){
    if(view->panel != NEWM_PANEL_NONE || newm_view_is_layer(view) || !is_wanted("window_close")) return;
    add_event(view->layout, "window_close", 0, newm_view_describe(view));
}

/*
 * Programs
 */
static void free_job(struct job* job){
    wl_list_remove(&job->link);
    if(job->output_source) wl_event_source_remove(job->output_source);
    wl_event_source_remove(job->process_source);
    if(job->output >= 0) close(job->output);
    close(job->process);
    newm_unref(job->function);
    free(job->text);
    free(job);
}

/* All there is, a pipe does not hold more than that. Returns 0 if there is not going to be any more */
static ssize_t read_output(struct job* job){
    char buffer[PIPE_SIZE];
    ssize_t n;
    do n = read(job->output, buffer, sizeof(buffer)); while(n < 0 && errno == EINTR);
    if(n <= 0) return n;
    job->text = realloc(job->text, job->size + n + 1);
    if(!job->text) abort();
    memcpy(job->text + job->size, buffer, n);
    job->size += n;
    job->text[job->size] = 0;
    return n;
}

static int handle_output(int fd, uint32_t mask, void* data){
    struct job* job = data;
    if(read_output(job)) return 0;
    wl_event_source_remove(job->output_source);
    job->output_source = NULL;
    return 0;
}

/* Something it has left running possibly still has the pipe, nobody waits for that */
static int handle_exit(int fd, uint32_t mask, void* data){
    struct job* job = data;
    int status = 0;
    while(waitpid(job->pid, &status, 0) < 0 && errno == EINTR);
    status = WIFEXITED(status) ? WEXITSTATUS(status) : 128 + WTERMSIG(status);
    if(!job->function){
        char json[64];
        snprintf(json, sizeof(json), "{\"pid\": %d, \"status\": %d}", (int)job->pid, status);
        free_job(job);
        wm_ipc_emit(get_wm()->server, "program", "ended", json);
        return 0;
    }
    if(job->output_source) read_output(job);

    struct newm_value* function = newm_ref(job->function);
    struct newm_value* arguments[] = { newm_string(job->text ? job->text : ""), newm_number(status) };
    free_job(job);
    newm_unref(newm_call(function, 2, arguments));
    newm_unref(arguments[0]);
    newm_unref(arguments[1]);
    newm_unref(function);
    return 0;
}

/* NULL if it could not be started. The shell writes to output unless that is negative */
static struct job* start_job(struct newm_layout* layout, const char* command, int output){
    pid_t pid = fork();
    if(pid == 0){
        setsid();
        if(output >= 0) dup2(output, STDOUT_FILENO);
        execl("/bin/sh", "/bin/sh", "-c", command, (char*)NULL);
        _exit(127);
    }
    int process = pid < 0 ? -1 : pidfd_open(pid, 0);
    if(process < 0){
        wlr_log_errno(WLR_ERROR, "Could not start %s", command);
        return NULL;
    }

    struct job* job = calloc(1, sizeof(struct job));
    if(!job) abort();
    *job = (struct job){ .pid = pid, .output = -1, .process = process };
    job->process_source = wl_event_loop_add_fd(layout->loop, job->process, WL_EVENT_READABLE, handle_exit, job);
    wl_list_insert(&jobs, &job->link);
    return job;
}

bool newm_script_exec(struct newm_layout* layout, const char* command, struct newm_value* function){
    int fds[2];
    if(pipe2(fds, O_CLOEXEC)) return false;
    struct job* job = start_job(layout, command, fds[1]);
    close(fds[1]);
    if(!job){
        close(fds[0]);
        return false;
    }
    fcntl(fds[0], F_SETFL, O_NONBLOCK);
    job->output = fds[0];
    job->function = newm_ref(function);
    job->output_source = wl_event_loop_add_fd(layout->loop, job->output, WL_EVENT_READABLE, handle_output, job);
    return true;
}

pid_t newm_script_spawn(struct newm_layout* layout, const char* command){
    struct job* job = start_job(layout, command, -1);
    return job ? job->pid : -1;
}

void newm_script_finish(void){
    struct hook* hook, *tmp_hook;
    wl_list_for_each_safe(hook, tmp_hook, &hooks, link) remove_hook(hook);
    struct event* event, *tmp_event;
    wl_list_for_each_safe(event, tmp_event, &events, link) free_event(event);
    struct job* job, *tmp_job;
    wl_list_for_each_safe(job, tmp_job, &jobs, link) free_job(job);
    if(deliver_source) wl_event_source_remove(deliver_source);
    deliver_source = NULL;
}
