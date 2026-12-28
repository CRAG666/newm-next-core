#ifndef NEWM_H
#define NEWM_H

#include "newm_value.h"

/*
 * The whole window manager. A frontend provides nothing but the configuration, written in whatever language it embeds.
 * Everything happens in the thread calling newm_main.
 */
struct newm_frontend {
    const char* name;
    const char* extension; // Of the configuration: ~/.config/newm/config.<extension>
    const char* default_config; // Path, used if the user has none or if it fails on startup
    const char* session_command; // What the greeter starts

    /* Runs the file and returns a table, or NULL and an error to be freed by the caller */
    struct newm_value* (*load)(const char* path, char** error);

    /* Runs code in the configuration in use, for newmctl eval. Possibly NULL */
    struct newm_value* (*eval)(const char* code, char** error);
};

int newm_main(int argc, char** argv, const struct newm_frontend* frontend);

/*
 * Everything a configuration can do, by name: "move", "toggle_overview", .. see doc/actions.md. Returns a new reference, on
 * failure NULL and an error to be freed by the caller. Before the compositor runs only those not depending on it succeed.
 */
struct newm_value* newm_action(const char* name, size_t argc, struct newm_value* const* argv, char** error);
bool newm_has_action(const char* name);

#endif
