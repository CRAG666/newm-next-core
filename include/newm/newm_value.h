#ifndef NEWM_VALUE_H
#define NEWM_VALUE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/*
 * What is exchanged with the language of the configuration. NULL is nil / None. Values are reference counted and, apart from
 * building them, immutable.
 */
enum newm_type {
    NEWM_NIL,
    NEWM_BOOL,
    NEWM_NUMBER,
    NEWM_STRING,
    NEWM_LIST,
    NEWM_TABLE, // In the order of insertion
    NEWM_FUNCTION,
    NEWM_LAYOUT // The object whose methods are the actions, see newm_action
};

/* Returns a new reference. Errors are up to the frontend, which reports them and returns NULL */
typedef struct newm_value* (*newm_function_t)(void* data, size_t argc, struct newm_value* const* argv);

struct newm_value {
    enum newm_type type;
    unsigned refs;
    union {
        bool boolean;
        double number;
        char* string;
        struct {
            struct newm_value** items;
            char** keys; // Only for tables
            uint32_t* index; // Of larger tables, open addressing with twice the capacity: position + 1
            uint32_t n, capacity; // The latter is a power of two
        } list;
        struct {
            newm_function_t call;
            void (*destroy)(void* data);
            void* data;
            char* name; // What is shown to the user, possibly NULL
        } function;
    };
};

struct newm_value* newm_bool(bool boolean);
struct newm_value* newm_number(double number);
struct newm_value* newm_string(const char* string); // NULL for NULL
struct newm_value* newm_list(void);
struct newm_value* newm_table(void);
struct newm_value* newm_function(newm_function_t call, void (*destroy)(void* data), void* data);
struct newm_value* newm_layout_value(void);

/* Both take over the reference to item */
void newm_list_add(struct newm_value* list, struct newm_value* item);
void newm_table_set(struct newm_value* table, const char* key, struct newm_value* item);

struct newm_value* newm_ref(struct newm_value* value);
void newm_unref(struct newm_value* value);

static inline enum newm_type newm_type(const struct newm_value* value){
    return value ? value->type : NEWM_NIL;
}

/* Do not return a new reference */
struct newm_value* newm_get(const struct newm_value* table, const char* key);
struct newm_value* newm_at(const struct newm_value* list, size_t index);
size_t newm_length(const struct newm_value* list);

double newm_to_number(const struct newm_value* value, double fallback);
const char* newm_to_string(const struct newm_value* value, const char* fallback);
bool newm_to_bool(const struct newm_value* value, bool fallback);

/* NULL if value is not a function */
struct newm_value* newm_call(struct newm_value* function, size_t argc, struct newm_value* const* argv);

struct json_object;
struct json_object* newm_to_json(const struct newm_value* value);
struct newm_value* newm_from_json(struct json_object* json);

#endif
