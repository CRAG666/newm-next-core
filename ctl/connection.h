#ifndef CONNECTION_H
#define CONNECTION_H

#include <glob.h>
#include <json.h>

struct connection {
    int fd;
    char* received;
    size_t size;
    size_t capacity;
    size_t consumed;
};

void die(const char* format, ...) __attribute__((noreturn, format(printf, 1, 2)));

const char* get_runtime_dir(void);
void find_sockets(glob_t* sockets);
#define TIMEOUT_SECONDS 5.

void set_timeout(int fd, double seconds); // 0 for none

int try_connect(const char* path); // -1 on failure
int connect_to(const char* path, const char** error); // By default to the only instance, -1 on failure
struct connection open_connection(const char* path);
void close_connection(struct connection* connection);

void send_request(struct connection* connection, const char* key, struct json_object* value); // Takes over value
struct json_object* receive(struct connection* connection);
struct json_object* receive_reply(struct connection* connection);

struct json_object* get(struct json_object* object, const char* key);
const char* text(struct json_object* object, const char* key);

#endif
