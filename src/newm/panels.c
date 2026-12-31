#include <errno.h>
#include <signal.h>
#include <spawn.h>
#include <stdlib.h>
#include <string.h>
#include <sys/pidfd.h>
#include <sys/wait.h>
#include <unistd.h>
#include <wlr/util/log.h>

#include "wm/wm_memory.h"

#include "layout.h"

#define MIN_RUNTIME 5. // Seconds, below it is considered to be crashing
#define RETRY_DELAY 25000 // ms
#define NOT_FOUND 127 // Exit status, as in a shell

/* The programs providing panels, restarted when they end */
static struct panel {
    pid_t pid; // 0 if not running
    char* running; // Command of it
    char* requested; // By newm_panels_request, instead of the configured one
    double started;
    bool missing;
    struct wl_event_source* exited; // Its pidfd
    struct wl_event_source* retry;
} panels[NEWM_N_PANELS];

/* NULL if there is none, or if an action takes its place */
static const char* command(enum newm_panel panel){
    if(panels[panel].requested) return panels[panel].requested;
    if(panel == NEWM_PANEL_LOCK && conf.lock_action && !(newm->auth && newm_auth_is_greeter(newm->auth))) return NULL;
    if(panel == NEWM_PANEL_LAUNCHER && conf.launcher_action) return NULL;
#define COMMAND(constant, name) case NEWM_PANEL_##constant: return conf.name##_cmd;
    switch(panel){
    NEWM_PANELS(COMMAND)
    default: return NULL;
    }
#undef COMMAND
}

static const char* directory(enum newm_panel panel){
#define DIRECTORY(constant, name) case NEWM_PANEL_##constant: return conf.name##_cwd;
    switch(panel){
    NEWM_PANELS(DIRECTORY)
    default: return NULL;
    }
#undef DIRECTORY
}

static void start(struct panel* panel);

static void end(struct panel* panel){
    if(panel->exited) wl_event_source_remove(panel->exited);
    panel->exited = NULL;
    if(!panel->pid) return;
    kill(panel->pid, SIGKILL);
    waitpid(panel->pid, NULL, 0);
    panel->pid = 0;
}

static int handle_exited(int fd, uint32_t mask, void* data){
    struct panel* panel = data;
    int status = 0;
    waitpid(panel->pid, &status, 0);
    panel->missing = WIFEXITED(status) && WEXITSTATUS(status) == NOT_FOUND;
    if(panel->missing) wlr_log(WLR_ERROR, "Could not run %s", panel->running);
    else wlr_log(WLR_INFO, "Panel with pid %d ended", panel->pid);
    panel->pid = 0;
    wl_event_source_remove(panel->exited);
    panel->exited = NULL;

    /* Nobody wants to wait in front of a locked screen, as long as this does not happen all the time */
    if(newm_now() - panel->started > MIN_RUNTIME) start(panel);
    else wl_event_source_timer_update(panel->retry, RETRY_DELAY);
    return 0;
}

/* An error if it can not be executed, which is known right away: Locking without a program to unlock would be too late to notice */
static int spawn(pid_t* pid, const char* command, const char* directory){
    char* words = strdup(command), *rest = words, *word;
    char** argv = calloc(strlen(command) + 2, sizeof(char*));
    if(!words || !argv) abort();
    size_t argc = 0;
    while((word = strsep(&rest, " "))) if(*word) argv[argc++] = word;

    posix_spawn_file_actions_t actions;
    posix_spawn_file_actions_init(&actions);
    int error = directory ? posix_spawn_file_actions_addchdir_np(&actions, directory) : 0;
    wm_memory_allow_huge_pages(true);
    if(!error) error = argc ? posix_spawnp(pid, argv[0], &actions, NULL, argv, environ) : ENOENT;
    wm_memory_allow_huge_pages(false);
    posix_spawn_file_actions_destroy(&actions);
    free(argv);
    free(words);
    return error;
}

static void start(struct panel* panel){
    const char* cmd = command(panel - panels), *cwd = directory(panel - panels);
    if(panel->retry) wl_event_source_timer_update(panel->retry, 0); // A second one would take the place of the first
    if(!cmd) return;

    wlr_log(WLR_INFO, "Starting %s", cmd);
    free(panel->running);
    panel->running = strdup(cmd);
    panel->started = newm_now();
    int error = spawn(&panel->pid, cmd, cwd);
    panel->missing = error;
    if(error){
        wlr_log(WLR_ERROR, "Could not run %s: %s", cmd, strerror(error));
        panel->pid = 0;
        wl_event_source_timer_update(panel->retry, RETRY_DELAY);
        return;
    }
    int fd = pidfd_open(panel->pid, 0);
    if(fd < 0){
        wlr_log_errno(WLR_ERROR, "Could not watch %s", cmd);
        end(panel);
        wl_event_source_timer_update(panel->retry, RETRY_DELAY);
        return;
    }
    panel->exited = wl_event_loop_add_fd(newm->loop, fd, WL_EVENT_READABLE, handle_exited, panel);
    close(fd); // Duplicated by the event loop
}

static int handle_retry(void* data){
    start(data);
    return 0;
}

void newm_panels_start(struct newm_layout* layout){
    for(size_t i=0; i<NEWM_N_PANELS; i++){
        panels[i].retry = wl_event_loop_add_timer(layout->loop, handle_retry, &panels[i]);
        start(&panels[i]);
    }
}

static void restart_changed(struct panel* panel){
    if(!panel->retry) return;
    const char* cmd = command(panel - panels);
    if(!panel->pid){
        start(panel);
    }else if(!cmd || strcmp(cmd, panel->running)){
        /* Nobody could unlock without it */
        if(panel - panels == NEWM_PANEL_LOCK && newm_layout_is_locked(newm)) return;
        end(panel);
        start(panel);
    }
}

void newm_panels_reconfigure(void){
    for(size_t i=0; i<NEWM_N_PANELS; i++) restart_changed(&panels[i]);
}

bool newm_panels_request(const char* name, const char* cmd){
    static const char* const names[] = {
#define NAME(constant, name) #name,
        NEWM_PANELS(NAME)
#undef NAME
    };
    size_t i = 0;
    while(i < NEWM_N_PANELS && strcmp(names[i], name)) i++;
    if(i == NEWM_N_PANELS) return false;
    if(!cmd && i == NEWM_PANEL_LOCK) cmd = NEWM_OWN_PANEL "lock";
    if(!cmd && i == NEWM_PANEL_LAUNCHER) cmd = NEWM_OWN_PANEL "launcher";
    if(!cmd) return false;
    free(panels[i].requested);
    panels[i].requested = strdup(cmd);
    panels[i].missing = false;
    restart_changed(&panels[i]);
    return true;
}

void newm_panels_stop(void){
    for(size_t i=0; i<NEWM_N_PANELS; i++){
        struct panel* panel = &panels[i];
        end(panel);
        if(panel->retry) wl_event_source_remove(panel->retry);
        free(panel->running);
        free(panel->requested);
        *panel = (struct panel){ 0 };
    }
}

enum newm_panel newm_panels_find(pid_t pid){
    for(size_t i=0; pid > 0 && i<NEWM_N_PANELS; i++) if(panels[i].pid == pid) return i;
    return NEWM_PANEL_NONE;
}

bool newm_panels_available(enum newm_panel panel){
    return command(panel) && !panels[panel].missing;
}
