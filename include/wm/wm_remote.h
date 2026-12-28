#ifndef WM_REMOTE_H
#define WM_REMOTE_H

#include <stdbool.h>
#include <stddef.h>

struct wm_output;
struct wm_view;

/*
 * Seeing and using windows by request, for programs (e.g. agents) rather than for people: Sent to the window itself, wherever
 * it is and whatever covers it. Coordinates are those of the window, no matter how it is scaled on the screen
 */
#define WM_REMOTE_ACTIONS "capture|hover|click|press|release|scroll|type|key"

bool wm_remote_has_action(const char* action);
bool wm_remote_run(struct wm_view* view, size_t argc, const char** argv, char** message);

/* argv: <file> [<longest side>]. The pixels are written to the file, message describes them */
bool wm_remote_capture_output(struct wm_output* output, size_t argc, const char** argv, char** message);

#endif
