#ifndef WM_IPC_SWAY_H
#define WM_IPC_SWAY_H

#include <stdint.h>

struct json_object;
struct wm_server;

/*
 * What sway and i3 offer, for programs made for them: swaymsg, Quickshell.I3, waybar, .. On the same socket as newmctl, which is
 * exported as SWAYSOCK and I3SOCK as well. Messages start with "i3-ipc", followed by length and type of the payload.
 */
#define WM_IPC_SWAY_MAGIC "i3-ipc"

/* Returns the reply, subscribed are the bits of wm_ipc_find_event */
struct json_object* wm_ipc_sway_request(struct wm_server* server, uint32_t type, const char* payload, uint32_t* subscribed);

/* Translates an event, which possibly are several ones there */
typedef void (*wm_ipc_sway_send_t)(void* target, uint32_t type, struct json_object* payload);
void wm_ipc_sway_event(struct wm_server* server, const char* name, const char* change, struct json_object* data, wm_ipc_sway_send_t send, void* target);

#endif
