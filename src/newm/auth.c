#include <errno.h>
#include <json.h>
#include <pthread.h>
#include <pwd.h>
#include <security/pam_appl.h>
#include <stdlib.h>
#include <string.h>
#include <sys/eventfd.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>
#include <wlr/util/log.h>

#include "layout.h"
#include "wm/wm.h"
#include "wm/wm_ipc.h"

#define SERVICE "login"
#define MAX_REPLY (1 << 20)

/*
 * Who asks for a password: PAM to unlock, greetd to log in. Both take their time, so they are talked to in a thread - one
 * task after the other, the next one is not started before the last one has been noticed.
 */
enum task { TASK_VERIFY, TASK_ALLOW_AGENTS, TASK_GREETD_USER, TASK_GREETD_CRED, TASK_GREETD_START };
enum outcome { OUTCOME_FAILURE, OUTCOME_SUCCESS, OUTCOME_MESSAGE };

struct newm_auth {
    struct newm_layout* layout;
    bool greeter;
    char* user; // To log in

    struct json_object* request;
    int request_id;
    bool allows_agents;
    bool lock_waits; // For the password of agents to be verified

    /* The task, not to be touched while it is running */
    bool running;
    pthread_t thread;
    enum task task;
    char* secret;
    int greetd; // -1 if not connected
    enum outcome outcome;
    char* message;

    int done; // eventfd
    struct wl_event_source* done_source;
};

/*
 * Thread
 */
static int converse(int n, const struct pam_message** messages, struct pam_response** responses, void* data){
    struct pam_response* result = calloc(n, sizeof(struct pam_response));
    if(!result) return PAM_BUF_ERR;
    for(int i=0; i<n; i++) if(messages[i]->msg_style == PAM_PROMPT_ECHO_OFF || messages[i]->msg_style == PAM_PROMPT_ECHO_ON) result[i].resp = strdup(data);
    *responses = result;
    return PAM_SUCCESS;
}

static enum outcome verify(const char* user, char* secret){
    pam_handle_t* pam;
    struct pam_conv conversation = { converse, secret };
    int status = pam_start(SERVICE, user, &conversation, &pam);
    if(status != PAM_SUCCESS){
        wlr_log(WLR_ERROR, "Could not start PAM: %s", pam_strerror(NULL, status));
        return OUTCOME_FAILURE;
    }
    status = pam_authenticate(pam, 0);
    if(status == PAM_SUCCESS) status = pam_acct_mgmt(pam, 0);
    /* An expired password is still the right one, there is no way to change it here */
    bool valid = status == PAM_SUCCESS || status == PAM_NEW_AUTHTOK_REQD;
    if(status != PAM_SUCCESS) wlr_log(WLR_INFO, "Password %s: %s", valid ? "accepted" : "refused", pam_strerror(pam, status));
    if(valid) pam_setcred(pam, PAM_REFRESH_CRED);
    pam_end(pam, status);
    return valid ? OUTCOME_SUCCESS : OUTCOME_FAILURE;
}

static bool transfer(int fd, void* data, size_t size, bool sending){
    for(char* at = data; size > 0;){
        ssize_t n = sending ? send(fd, at, size, MSG_NOSIGNAL) : recv(fd, at, size, 0);
        if(n < 0 && errno == EINTR) continue;
        if(n <= 0) return false;
        at += n;
        size -= n;
    }
    return true;
}

static bool greetd_connect(struct newm_auth* auth){
    if(auth->greetd >= 0) return true;
    const char* path = getenv("GREETD_SOCK");
    struct sockaddr_un address = { .sun_family = AF_UNIX };
    if(!path || strlen(path) >= sizeof(address.sun_path)){
        wlr_log(WLR_ERROR, "Not in a greetd session");
        return false;
    }
    strcpy(address.sun_path, path);
    auth->greetd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if(auth->greetd >= 0 && !connect(auth->greetd, (struct sockaddr*)&address, sizeof(address))) return true;
    wlr_log_errno(WLR_ERROR, "Could not connect to greetd");
    if(auth->greetd >= 0) close(auth->greetd);
    auth->greetd = -1;
    return false;
}

/* Takes over message, returns NULL if greetd is not reachable */
static struct json_object* greetd_call(struct newm_auth* auth, struct json_object* message){
    struct json_object* reply = NULL;
    const char* text = json_object_to_json_string(message);
    uint32_t size = strlen(text);
    if(greetd_connect(auth)){
        bool ok = transfer(auth->greetd, &size, sizeof(size), true) && transfer(auth->greetd, (char*)text, size, true) &&
            transfer(auth->greetd, &size, sizeof(size), false) && size < MAX_REPLY;
        char* received = ok ? calloc(size + 1, 1) : NULL;
        if(received && transfer(auth->greetd, received, size, false)) reply = json_tokener_parse(received);
        free(received);
        if(!reply){
            wlr_log(WLR_ERROR, "Lost connection to greetd");
            close(auth->greetd);
            auth->greetd = -1;
        }
    }
    json_object_put(message);
    return reply;
}

static struct json_object* greetd_message(const char* type, const char* key, const char* value){
    struct json_object* message = json_object_new_object();
    json_object_object_add(message, "type", json_object_new_string(type));
    if(key) json_object_object_add(message, key, value ? json_object_new_string(value) : NULL);
    return message;
}

static const char* get(struct json_object* object, const char* key){
    const char* value = json_object_get_string(json_object_object_get(object, key));
    return value ? value : "";
}

static enum outcome greetd_run(struct newm_auth* auth){
    struct json_object* message;
    if(auth->task == TASK_GREETD_USER){
        json_object_put(greetd_call(auth, greetd_message("cancel_session", NULL, NULL)));
        message = greetd_message("create_session", "username", auth->user);
    }else if(auth->task == TASK_GREETD_CRED){
        message = greetd_message("post_auth_message_response", "response", auth->secret);
    }else{
        message = greetd_message("start_session", NULL, NULL);
        struct json_object* command = json_object_new_array();
        json_object_array_add(command, json_object_new_string(auth->layout->frontend->session_command));
        json_object_object_add(message, "cmd", command);
    }

    while(true){
        struct json_object* reply = greetd_call(auth, message);
        enum outcome outcome = OUTCOME_FAILURE;
        const char* type = get(reply, "type"), *kind = get(reply, "auth_message_type");
        bool informs = !strcmp(type, "auth_message") && (!strcmp(kind, "info") || !strcmp(kind, "error"));
        if(informs){
            wlr_log(WLR_INFO, "greetd: %s", get(reply, "auth_message"));
            message = greetd_message("post_auth_message_response", "response", NULL);
        }else if(!strcmp(type, "auth_message")){
            auth->message = strdup(get(reply, "auth_message"));
            outcome = OUTCOME_MESSAGE;
        }else if(!strcmp(type, "success")){
            outcome = OUTCOME_SUCCESS;
        }else{
            wlr_log(WLR_INFO, "greetd: %s", get(reply, "description"));
        }
        json_object_put(reply);
        if(!informs) return outcome;
    }
}

static void* run(void* data){
    struct newm_auth* auth = data;
    auth->outcome = auth->task == TASK_VERIFY || auth->task == TASK_ALLOW_AGENTS ? verify(auth->user, auth->secret) : greetd_run(auth);
    eventfd_write(auth->done, 1);
    return NULL;
}

/*
 * Main thread
 */
static void forget_secret(struct newm_auth* auth){
    if(auth->secret) explicit_bzero(auth->secret, strlen(auth->secret));
    free(auth->secret);
    auth->secret = NULL;
}

static void start(struct newm_auth* auth, enum task task, const char* secret){
    auth->task = task;
    auth->secret = secret ? strdup(secret) : NULL;
    auth->running = !pthread_create(&auth->thread, NULL, run, auth);
    if(auth->running) return;
    wlr_log(WLR_ERROR, "Could not start thread");
    auth->outcome = OUTCOME_FAILURE;
    eventfd_write(auth->done, 1);
}

/* Takes over request */
static void publish(struct newm_auth* auth, struct json_object* request){
    json_object_put(auth->request);
    auth->request = request;
    auth->request_id++;
    if(auth->layout->ipc) newm_ipc_auth(auth->layout->ipc);
    if(auth->layout->bus) newm_bus_auth(auth->layout->bus);
}

static void request_cred(struct newm_auth* auth, const char* message){
    struct json_object* request = json_object_new_object();
    json_object_object_add(request, "kind", json_object_new_string("auth_request_cred"));
    json_object_object_add(request, "user", json_object_new_string(auth->user));
    json_object_object_add(request, "message", json_object_new_string(message));
    publish(auth, request);
}

static void set_agents(struct newm_auth* auth, bool allowed, const char* change){
    auth->allows_agents = allowed;
    wm_ipc_emit(get_wm()->server, "agents", change, allowed ? "{\"allowed\": true}" : "{\"allowed\": false}");
}

static int handle_done(int fd, uint32_t mask, void* data){
    struct newm_auth* auth = data;
    eventfd_t value;
    eventfd_read(fd, &value);
    if(auth->running) pthread_join(auth->thread, NULL);
    auth->running = false;
    forget_secret(auth);

    if(auth->outcome == OUTCOME_MESSAGE){
        request_cred(auth, auth->message);
        free(auth->message);
        auth->message = NULL;
    }else if(auth->task == TASK_ALLOW_AGENTS){
        bool accepted = auth->outcome == OUTCOME_SUCCESS;
        set_agents(auth, accepted, accepted ? "on" : "refused");
        if(auth->lock_waits) request_cred(auth, "Password?");
        auth->lock_waits = false;
    }else if(auth->task == TASK_VERIFY){
        if(auth->outcome == OUTCOME_SUCCESS) newm_layout_unlock(auth->layout);
        else request_cred(auth, "Password?");
    }else if(auth->task == TASK_GREETD_START){
        newm_layout_terminate(auth->layout);
    }else if(auth->outcome == OUTCOME_SUCCESS){
        start(auth, TASK_GREETD_START, NULL);
    }else{
        newm_auth_init_session(auth);
    }
    return 0;
}

struct newm_auth* newm_auth_create(struct newm_layout* layout){
    struct newm_auth* auth = calloc(1, sizeof(struct newm_auth));
    if(!auth) abort();
    auth->layout = layout;
    auth->greetd = -1;
    const struct passwd* user = getpwuid(getuid());
    if(!user) wlr_log(WLR_ERROR, "Could not find current user, there is no way to unlock");
    auth->greeter = user && !strcmp(user->pw_name, conf.greeter_user);
    auth->user = strdup(user ? user->pw_name : "");
    auth->done = eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
    auth->done_source = wl_event_loop_add_fd(layout->loop, auth->done, WL_EVENT_READABLE, handle_done, auth);
    return auth;
}

void newm_auth_destroy(struct newm_auth* auth){
    if(auth->running) pthread_join(auth->thread, NULL);
    wl_event_source_remove(auth->done_source);
    close(auth->done);
    if(auth->greetd >= 0) close(auth->greetd);
    forget_secret(auth);
    json_object_put(auth->request);
    free(auth->message);
    free(auth->user);
    free(auth);
}

bool newm_auth_is_greeter(const struct newm_auth* auth){
    return auth->greeter;
}

void newm_auth_init_session(struct newm_auth* auth){
    struct json_object* request = json_object_new_object(), *users = json_object_new_array();
    const struct passwd* user;
    setpwent();
    while((user = getpwent())){
        if(strstr(user->pw_shell, "nologin") || strstr(user->pw_shell, "/false") || !strcmp(user->pw_name, conf.greeter_user)) continue;
        json_object_array_add(users, json_object_new_string(user->pw_name));
    }
    endpwent();
    json_object_object_add(request, "kind", json_object_new_string("auth_request_user"));
    json_object_object_add(request, "users", users);
    publish(auth, request);
}

void newm_auth_lock(struct newm_auth* auth){
    auth->lock_waits = auth->running && auth->task == TASK_ALLOW_AGENTS;
    /* Do not disturb whoever is about to enter it */
    if(auth->greeter || auth->running || auth->request) return;
    request_cred(auth, "Password?");
}

struct json_object* newm_auth_request(const struct newm_auth* auth, int* id){
    *id = auth->request_id;
    return auth->request;
}

void newm_auth_reply(struct newm_auth* auth, int id, struct json_object* reply){
    if(!auth->request || auth->running || id != auth->request_id) return;
    bool wants_user = !strcmp(get(auth->request, "kind"), "auth_request_user");
    struct json_object* value = json_object_object_get(reply, wants_user ? "user" : "cred");
    if(!json_object_is_type(value, json_type_string)) return;

    json_object_put(auth->request);
    auth->request = NULL;
    if(wants_user){
        free(auth->user);
        auth->user = strdup(json_object_get_string(value));
        start(auth, TASK_GREETD_USER, NULL);
    }else{
        start(auth, auth->greeter ? TASK_GREETD_CRED : TASK_VERIFY, json_object_get_string(value));
    }
}

bool newm_auth_allows_agents(const struct newm_auth* auth){
    return auth->allows_agents;
}

bool newm_auth_allow_agents(struct newm_auth* auth, const char* password){
    if(auth->greeter || auth->running || newm_layout_is_locked(auth->layout)) return false;
    start(auth, TASK_ALLOW_AGENTS, password);
    return true;
}

void newm_auth_refuse_agents(struct newm_auth* auth){
    set_agents(auth, false, "off");
}

void newm_auth_done(struct newm_auth* auth){
    auth->lock_waits = false;
    json_object_put(auth->request);
    auth->request = NULL;
    if(auth->layout->ipc) newm_ipc_auth(auth->layout->ipc);
    if(auth->layout->bus) newm_bus_auth(auth->layout->bus);
}
