#ifndef NEWM_KEYS_H
#define NEWM_KEYS_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

struct newm_value;
struct json_object;

/* One step of a binding: "L-C-h", or "L-" for modifiers on their own */
struct newm_press {
    uint32_t modifiers;
    char keysym[64];
    bool armed; // Has been pressed, not released yet
};

struct newm_binding {
    char* keys;
    struct newm_press* presses;
    size_t n, at;
    struct newm_value* action;
    struct newm_value* arguments; // List
};

struct newm_keys {
    struct newm_binding* bindings;
    size_t n;
};

/* bindings: List of [keys, action], or a table */
void newm_keys_set(struct newm_keys* keys, const struct newm_value* bindings);
void newm_keys_finish(struct newm_keys* keys);
void newm_keys_reset(struct newm_keys* keys); // Something else is happening

bool newm_keys_key(struct newm_keys* keys, bool pressed, const char* keysym, uint32_t modifiers, bool locked);
void newm_keys_modifiers(struct newm_keys* keys, uint32_t modifiers, uint32_t last, bool locked);

/* As if these keys of a binding had been pressed. False if there is none */
bool newm_keys_run(struct newm_keys* keys, const char* text);

struct json_object* newm_keys_describe(const struct newm_keys* keys);

/* Those relevant for bindings */
uint32_t newm_modifiers(uint32_t depressed);
/* "L", "S", .. - NULL and "" are always there */
bool newm_has_modifier(uint32_t modifiers, const char* name);

#endif
