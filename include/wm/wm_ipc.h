#ifndef WM_IPC_H
#define WM_IPC_H

#include <stdbool.h>
#include <wayland-server.h>

struct wm_server;
struct wm_view;
struct wm_keyboard;
struct wlr_input_device;
struct json_object;

/*
 * Socket used by newmctl, its path is exported as NEWMCTL_SOCKET. One JSON object per line in both directions:
 *
 * {"query": "outputs"}                          -> {"type": "reply", "success": true, "data": ..}
 * {"command": ["output", "eDP-1", "scale", "2"]}   {"type": "reply", "success": false, "error": ".."}
 * {"subscribe": ["window", "output"]}           -> a reply, and from then on
 *                                                  {"type": "event", "event": "window", "change": "title", "data": ..}
 *
 * Replies are sent in the order of the requests. Whatever is unknown here is passed on to the frontend, see
 * callback_command and callback_query in wm.h.
 */
struct wm_ipc {
    struct wm_server* wm_server;

    int fd; // -1 if there is no socket
    char* path;
    struct wl_event_source* source;

    struct wl_list clients; // wm_ipc_client::link
    struct wl_event_source* output_event; // Pending, one configuration causes several changes
    uint32_t subscribed; // Union of all clients, events nobody listens to are not even generated
};

void wm_ipc_init(struct wm_ipc* ipc, struct wm_server* server);
void wm_ipc_destroy(struct wm_ipc* ipc);

/* Never fatal, the compositor works without */
void wm_ipc_open(struct wm_ipc* ipc);

void wm_ipc_window_event(struct wm_view* view, const char* change);
void wm_ipc_output_event(struct wm_server* server);
void wm_ipc_input_event(struct wm_server* server, struct wlr_input_device* device, const char* change);
void wm_ipc_lock_event(struct wm_server* server);

/* What is done for the clients. Both error and message are owned by the caller, and possibly NULL */
struct json_object* wm_ipc_query(struct wm_server* server, const char* name, char** error);
bool wm_ipc_run(struct wm_server* server, size_t argc, const char** argv, char** message);
int wm_ipc_find_event(const char* name); // -1 if unknown

/* event: As in the subscription, e.g. "workspace" */
bool wm_ipc_has_listeners(struct wm_server* server, const char* event);

/* Event of the frontend, returns false if event is unknown or json is invalid */
bool wm_ipc_emit(struct wm_server* server, const char* event, const char* change, const char* json);

#endif
