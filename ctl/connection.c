#define _GNU_SOURCE

#include <stdarg.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <sys/un.h>
#include <unistd.h>

#include "connection.h"

void die(const char* format, ...){
    va_list args;
    va_start(args, format);
    fputs("newmctl: ", stderr);
    vfprintf(stderr, format, args);
    fputc('\n', stderr);
    va_end(args);
    exit(EXIT_FAILURE);
}

/*
 * Connection
 */
void set_timeout(int fd, double seconds){
    struct timeval timeout = { .tv_sec = seconds, .tv_usec = (seconds - (long)seconds) * 1e6 };
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));
}

int try_connect(const char* path){
    struct sockaddr_un address = { .sun_family = AF_UNIX };
    if(strlen(path) >= sizeof(address.sun_path)) return -1;
    strcpy(address.sun_path, path);
    int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if(fd < 0) return -1;
    if(connect(fd, (struct sockaddr*)&address, sizeof(address))){
        close(fd);
        return -1;
    }
    set_timeout(fd, TIMEOUT_SECONDS);
    return fd;
}

const char* get_runtime_dir(void){
    const char* directory = getenv("XDG_RUNTIME_DIR");
    if(!directory) die("XDG_RUNTIME_DIR is not set");
    return directory;
}

void find_sockets(glob_t* sockets){
    char* pattern;
    if(asprintf(&pattern, "%s/newmctl-*.sock", get_runtime_dir()) < 0) die("Out of memory");
    int error = glob(pattern, 0, NULL, sockets);
    free(pattern);
    if(error && error != GLOB_NOMATCH) die("Could not list the sockets");
}

static int connect_only_instance(const char** error){
    glob_t sockets = {0};
    find_sockets(&sockets);
    int found = -1;
    *error = "newm is not running";
    for(size_t i=0; i<sockets.gl_pathc; i++){
        int fd = try_connect(sockets.gl_pathv[i]);
        if(fd < 0) continue;
        if(found >= 0){
            close(found);
            close(fd);
            found = -1;
            *error = "Several instances are running, choose one of 'newmctl instances' by --instance";
            break;
        }
        found = fd;
    }
    globfree(&sockets);
    return found;
}

/* Programs which are still there after newm was started again only know about the previous one */
int connect_to(const char* path, const char** error){
    const char* known = path ? path : getenv("NEWMCTL_SOCKET");
    int fd = known ? try_connect(known) : -1;
    if(fd >= 0 || !path) return fd >= 0 ? fd : connect_only_instance(error);
    *error = "Could not connect to newm";
    return -1;
}

struct connection open_connection(const char* path){
    const char* error;
    struct connection connection = { .fd = connect_to(path, &error) };
    if(connection.fd < 0) die("%s", error);
    return connection;
}

void close_connection(struct connection* connection){
    close(connection->fd);
    free(connection->received);
    *connection = (struct connection){ .fd = -1 };
}

void send_request(struct connection* connection, const char* key, struct json_object* value){
    struct json_object* request = json_object_new_object();
    json_object_object_add(request, key, value);
    char* line;
    int length = asprintf(&line, "%s\n", json_object_to_json_string_ext(request, JSON_C_TO_STRING_PLAIN));
    if(length < 0) die("Out of memory");
    for(int sent=0; sent<length;){
        ssize_t n = send(connection->fd, line + sent, length - sent, MSG_NOSIGNAL);
        if(n < 0) break; // There will be no reply either
        sent += n;
    }
    free(line);
    json_object_put(request);
}

/* Returns NULL if there is nothing (any more), or too late */
struct json_object* receive(struct connection* connection){
    size_t searched = connection->consumed;
    while(true){
        char* start = connection->received + connection->consumed;
        char* newline = connection->size > searched ?
            memchr(connection->received + searched, '\n', connection->size - searched) : NULL;
        if(newline){
            *newline = '\0';
            connection->consumed = newline + 1 - connection->received;
            struct json_object* message = json_tokener_parse(start);
            if(!message) die("Received an invalid message");
            return message;
        }

        if(connection->consumed > 0){
            connection->size -= connection->consumed;
            memmove(connection->received, start, connection->size);
            connection->consumed = 0;
        }
        searched = connection->size;
        if(connection->size == connection->capacity){
            connection->capacity = connection->capacity ? 2 * connection->capacity : 1 << 14;
            connection->received = realloc(connection->received, connection->capacity);
            if(!connection->received) die("Out of memory");
        }
        ssize_t n = recv(connection->fd, connection->received + connection->size, connection->capacity - connection->size, 0);
        if(n <= 0) return NULL;
        connection->size += n;
    }
}

struct json_object* receive_reply(struct connection* connection){
    struct json_object* message = receive(connection);
    if(!message) die("newm does not answer");
    return message;
}

struct json_object* get(struct json_object* object, const char* key){
    return json_object_object_get(object, key);
}

const char* text(struct json_object* object, const char* key){
    const char* value = json_object_get_string(get(object, key));
    return value ? value : "Unknown";
}
