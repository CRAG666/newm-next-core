#ifndef WM_REMOTE_H
#define WM_REMOTE_H

#include <stdbool.h>
#include <stddef.h>

struct wm_output;
struct wm_server;
struct wm_view;

/*
 * Seeing and using windows by request, for programs (e.g. agents) rather than for people: Sent to the window itself, wherever
 * it is and whatever covers it. Coordinates are those of the window, no matter how it is scaled on the screen
 */
#define WM_REMOTE_ACTIONS "capture|size|rest|hover|click|press|release|scroll|type|key"
#define WM_REMOTE_CAPTURE "<file> [<longest side> [<x> <y> <width> <height> [<scale>]]]"

bool wm_remote_has_action(const char* action);
bool wm_remote_run(struct wm_view* view, size_t argc, const char** argv, char** message);

/* The pixels are written to the file, message is their size. A longest side of 0 is as large as it is, x etc. are pixels of the full size.
 * scale is how large they get at most, 1 by default. Without any of it borders are as they are just now, else they do not turn:
 * Two pictures only differ where something has changed */
bool wm_remote_capture_output(struct wm_output* output, size_t argc, const char** argv, char** message);

/* size, rest or one of the actions of the pointer, at a pixel of that picture in full size: For what is to be seen there. message is the id of the window */
bool wm_remote_run_at_output(struct wm_output* output, size_t argc, const char** argv, char** message);

/* type or key as at the real keyboard: For whatever has the focus, and with key bindings. focus tells what that is */
bool wm_remote_run_keyboard(struct wm_server* server, size_t argc, const char** argv, char** message);

/* What has been copied, written to argv[0], e.g. a named pipe */
bool wm_remote_read_clipboard(struct wm_server* server, size_t argc, const char** argv, char** message);

#endif
