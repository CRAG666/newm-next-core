#include <errno.h>
#include <json.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>
#include <wlr/util/log.h>

#include "layout.h"

/*
 * One JSON object per line in both directions. The path is exported as NEWM_SOCKET to everything started by newm.
 *
 * newm -> client
 *     {"type": "state", ..}                       see newm_layout_describe
 *     {"type": "auth", "id": .., "kind": "auth_request_cred" | "auth_request_user", ..}
 *     {"type": "auth_done"}                       there is no request (any more)
 *     {"type": "event", "name": .., "arg": ..}    see the action emit
 *     {"type": "result", "cmd": .., "msg": ..}
 *
 * client -> newm
 *     {"cmd": <see newm_layout_command>, "arg": ..}
 *     {"auth": <id>, "reply": {"cred": ..} | {"user": ..}}
 */

#define STATE_INTERVAL 100 // ms, it is sent at most this often
#define MAX_LINE (1 << 16)
#define MAX_PENDING (1 << 20)
#define READ_SIZE 4096

struct buffer {
    char* at;
    size_t size, capacity;
};

struct client {
    struct wl_list link; // newm_ipc::clients
    struct newm_ipc* ipc;
    struct wl_event_source* source;
    int fd;
    struct buffer in, out;
    bool gone; // Freed by the next cleanup, never while it is used
};

struct newm_ipc {
    struct newm_layout* layout;
    int fd;
    char* path;
    struct wl_event_source* source;
    struct wl_list clients;

    struct wl_event_source* state_timer;
    bool state_pending;
    char* state; // The one sent
};

static void append(struct buffer* buffer, const char* data, size_t size){
    if(buffer->size + size > buffer->capacity){
        buffer->capacity = 2 * (buffer->size + size);
        buffer->at = realloc(buffer->at, buffer->capacity);
        if(!buffer->at) abort();
    }
    memcpy(buffer->at + buffer->size, data, size);
    buffer->size += size;
}

static void consume(struct buffer* buffer, size_t size){
    buffer->size -= size;
    memmove(buffer->at, buffer->at + size, buffer->size);
}

static void destroy_client(struct client* client){
    wl_list_remove(&client->link);
    wl_event_source_remove(client->source);
    close(client->fd);
    free(client->in.at);
    free(client->out.at);
    free(client);
}

static void flush(struct client* client){
    size_t sent = 0;
    while(sent < client->out.size){
        ssize_t n = send(client->fd, client->out.at + sent, client->out.size - sent, MSG_NOSIGNAL);
        if(n < 0 && errno == EINTR) continue;
        if(n < 0 && errno != EAGAIN) client->gone = true;
        if(n < 0) break;
        sent += n;
    }
    consume(&client->out, sent);
    if(client->out.size > MAX_PENDING){
        wlr_log(WLR_INFO, "Client of NEWM_SOCKET does not read, dropping it");
        client->gone = true;
    }
    wl_event_source_fd_update(client->source, WL_EVENT_READABLE | (client->out.size ? WL_EVENT_WRITABLE : 0));
}

static void send_text(struct client* client, const char* text){
    append(&client->out, text, strlen(text));
    append(&client->out, "\n", 1);
    flush(client);
}

/* Takes over message */
static void send_json(struct client* client, struct json_object* message){
    send_text(client, json_object_to_json_string_ext(message, JSON_C_TO_STRING_PLAIN));
    json_object_put(message);
}

static void remove_gone(struct newm_ipc* ipc){
    struct client* client, *tmp;
    wl_list_for_each_safe(client, tmp, &ipc->clients, link) if(client->gone) destroy_client(client);
}

static void broadcast(struct newm_ipc* ipc, struct json_object* message){
    const char* text = json_object_to_json_string_ext(message, JSON_C_TO_STRING_PLAIN);
    struct client* client;
    wl_list_for_each(client, &ipc->clients, link) send_text(client, text);
    json_object_put(message);
}

static struct json_object* new_message(const char* type){
    struct json_object* message = json_object_new_object();
    json_object_object_add(message, "type", json_object_new_string(type));
    return message;
}

static struct json_object* auth_message(struct newm_ipc* ipc){
    int id;
    struct json_object* request = ipc->layout->auth ? newm_auth_request(ipc->layout->auth, &id) : NULL;
    if(!request) return new_message("auth_done");
    struct json_object* message = new_message("auth");
    json_object_object_add(message, "id", json_object_new_int(id));
    json_object_object_foreach(request, key, value) json_object_object_add(message, key, json_object_get(value));
    return message;
}

static char* state_message(struct newm_ipc* ipc){
    struct json_object* state = newm_layout_describe(ipc->layout);
    json_object_object_add(state, "type", json_object_new_string("state"));
    char* text = strdup(json_object_to_json_string_ext(state, JSON_C_TO_STRING_PLAIN));
    json_object_put(state);
    return text;
}

static int handle_state(void* data){
    struct newm_ipc* ipc = data;
    ipc->state_pending = false;
    if(wl_list_empty(&ipc->clients)) return 0;
    char* state = state_message(ipc);
    if(ipc->state && !strcmp(state, ipc->state)){
        free(state);
        return 0;
    }
    free(ipc->state);
    ipc->state = state;
    struct client* client;
    wl_list_for_each(client, &ipc->clients, link) send_text(client, state);
    remove_gone(ipc);
    return 0;
}

void newm_ipc_changed(struct newm_ipc* ipc){
    if(ipc->state_pending || wl_list_empty(&ipc->clients)) return;
    ipc->state_pending = true;
    wl_event_source_timer_update(ipc->state_timer, STATE_INTERVAL);
}

static void handle_message(struct client* client, struct json_object* message){
    struct newm_layout* layout = client->ipc->layout;
    struct json_object* auth = json_object_object_get(message, "auth");
    const char* command = json_object_get_string(json_object_object_get(message, "cmd"));
    if(auth){
        if(layout->auth) newm_auth_reply(layout->auth, json_object_get_int(auth), json_object_object_get(message, "reply"));
    }else if(command){
        char* text = NULL;
        newm_layout_command(layout, command, json_object_get_string(json_object_object_get(message, "arg")), &text);
        struct json_object* result = new_message("result");
        json_object_object_add(result, "cmd", json_object_new_string(command));
        json_object_object_add(result, "msg", text ? json_object_new_string(text) : NULL);
        free(text);
        send_json(client, result);
    }
}

static void read_messages(struct client* client){
    char received[READ_SIZE];
    ssize_t n = recv(client->fd, received, sizeof(received), 0);
    if(n < 0 && (errno == EAGAIN || errno == EINTR)) return;
    if(n <= 0){
        client->gone = true;
        return;
    }
    append(&client->in, received, n);

    size_t start = 0;
    char* end;
    while(!client->gone && (end = memchr(client->in.at + start, '\n', client->in.size - start))){
        *end = '\0';
        struct json_object* message = json_tokener_parse(client->in.at + start);
        start = end - client->in.at + 1;
        if(json_object_is_type(message, json_type_object)) handle_message(client, message);
        else wlr_log(WLR_INFO, "Invalid message on NEWM_SOCKET");
        json_object_put(message);
    }
    consume(&client->in, start);
    /* Passwords have been in there */
    explicit_bzero(client->in.at + client->in.size, client->in.capacity - client->in.size);
    explicit_bzero(received, sizeof(received));
    if(client->in.size > MAX_LINE) client->gone = true;
}

static int handle_client(int fd, uint32_t mask, void* data){
    struct client* client = data;
    if(mask & WL_EVENT_WRITABLE) flush(client);
    if(mask & (WL_EVENT_READABLE | WL_EVENT_HANGUP | WL_EVENT_ERROR)) read_messages(client);
    remove_gone(client->ipc);
    return 0;
}

static int handle_connection(int fd, uint32_t mask, void* data){
    struct newm_ipc* ipc = data;
    int client_fd = accept4(fd, NULL, NULL, SOCK_CLOEXEC | SOCK_NONBLOCK);
    if(client_fd < 0) return 0;
    struct client* client = calloc(1, sizeof(struct client));
    if(!client) abort();
    client->ipc = ipc;
    client->fd = client_fd;
    client->source = wl_event_loop_add_fd(ipc->layout->loop, client_fd, WL_EVENT_READABLE, handle_client, client);
    wl_list_insert(&ipc->clients, &client->link);

    send_json(client, auth_message(ipc));
    char* state = state_message(ipc);
    send_text(client, state);
    free(state);
    remove_gone(ipc);
    return 0;
}

struct newm_ipc* newm_ipc_create(struct newm_layout* layout){
    const char* directory = getenv("XDG_RUNTIME_DIR");
    char* path;
    if(asprintf(&path, "%s/newm-%d.sock", directory ? directory : "/tmp", getpid()) < 0) abort();
    struct sockaddr_un address = { .sun_family = AF_UNIX };
    int fd = -1;
    if(strlen(path) < sizeof(address.sun_path)){
        strcpy(address.sun_path, path);
        unlink(path);
        fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
        mode_t mask = umask(0177);
        bool bound = fd >= 0 && !bind(fd, (struct sockaddr*)&address, sizeof(address));
        umask(mask);
        if(!bound || listen(fd, 8)){
            if(fd >= 0) close(fd);
            fd = -1;
        }
    }
    if(fd < 0){
        /* Never fatal, newm is usable without */
        wlr_log(WLR_ERROR, "Could not open %s", path);
        free(path);
        return NULL;
    }

    struct newm_ipc* ipc = calloc(1, sizeof(struct newm_ipc));
    if(!ipc) abort();
    ipc->layout = layout;
    ipc->fd = fd;
    ipc->path = path;
    wl_list_init(&ipc->clients);
    ipc->source = wl_event_loop_add_fd(layout->loop, fd, WL_EVENT_READABLE, handle_connection, ipc);
    ipc->state_timer = wl_event_loop_add_timer(layout->loop, handle_state, ipc);
    setenv("NEWM_SOCKET", path, true);
    return ipc;
}

void newm_ipc_destroy(struct newm_ipc* ipc){
    struct client* client, *tmp;
    wl_list_for_each_safe(client, tmp, &ipc->clients, link) destroy_client(client);
    wl_event_source_remove(ipc->source);
    wl_event_source_remove(ipc->state_timer);
    close(ipc->fd);
    unlink(ipc->path);
    free(ipc->path);
    free(ipc->state);
    free(ipc);
}

/*
 * The following are possibly called while handling a message of a client, those gone are removed later
 */
bool newm_ipc_emit(struct newm_ipc* ipc, const char* name, struct json_object* argument){
    struct json_object* message = new_message("event");
    json_object_object_add(message, "name", json_object_new_string(name));
    json_object_object_add(message, "arg", argument);
    bool heard = !wl_list_empty(&ipc->clients);
    broadcast(ipc, message);
    return heard;
}

void newm_ipc_auth(struct newm_ipc* ipc){
    broadcast(ipc, auth_message(ipc));
}
