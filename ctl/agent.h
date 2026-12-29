#ifndef AGENT_H
#define AGENT_H

#include <stddef.h>

struct connection;

/* screenshot, open, wait and dragging, -1 if it is something else */
int agent_run(struct connection* connection, size_t argc, char** argv);

/* on, off, toggle or status of what the following offers. Asks for the password to turn it on */
int agent_switch(const char* path, const char* word);

/* Until the end of the standard input */
int agent_serve_mcp(const char* path);

#endif
