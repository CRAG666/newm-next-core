#include <json.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>

#include "newm/newm_value.h"

#define SMALL_TABLE 8 // Up to this size comparing all keys is faster

static struct newm_value* create(enum newm_type type){
    struct newm_value* value = calloc(1, sizeof(struct newm_value));
    if(!value) abort();
    value->type = type;
    value->refs = 1;
    return value;
}

struct newm_value* newm_bool(bool boolean){
    struct newm_value* value = create(NEWM_BOOL);
    value->boolean = boolean;
    return value;
}

struct newm_value* newm_number(double number){
    struct newm_value* value = create(NEWM_NUMBER);
    value->number = number;
    return value;
}

struct newm_value* newm_string(const char* string){
    if(!string) return NULL;
    struct newm_value* value = create(NEWM_STRING);
    value->string = strdup(string);
    return value;
}

struct newm_value* newm_list(void){
    return create(NEWM_LIST);
}

struct newm_value* newm_table(void){
    return create(NEWM_TABLE);
}

struct newm_value* newm_function(newm_function_t call, void (*destroy)(void* data), void* data){
    struct newm_value* value = create(NEWM_FUNCTION);
    value->function.call = call;
    value->function.destroy = destroy;
    value->function.data = data;
    return value;
}

struct newm_value* newm_layout_value(void){
    return create(NEWM_LAYOUT);
}

static void append(struct newm_value* list, struct newm_value* item){
    if(list->list.n == list->list.capacity){
        list->list.capacity = list->list.capacity ? 2 * list->list.capacity : 4;
        list->list.items = realloc(list->list.items, list->list.capacity * sizeof(*list->list.items));
        if(list->type == NEWM_TABLE) list->list.keys = realloc(list->list.keys, list->list.capacity * sizeof(*list->list.keys));
        if(!list->list.items || (list->type == NEWM_TABLE && !list->list.keys)) abort();
    }
    list->list.items[list->list.n++] = item;
}

void newm_list_add(struct newm_value* list, struct newm_value* item){
    append(list, item);
}

static uint32_t hash(const char* key){
    uint32_t value = 2166136261u;
    for(; *key; key++) value = (value ^ (unsigned char)*key) * 16777619u;
    return value;
}

/* Returns SIZE_MAX if there is none */
static size_t find(const struct newm_value* table, const char* key){
    if(!table->list.index){
        for(size_t i=0; i<table->list.n; i++) if(!strcmp(table->list.keys[i], key)) return i;
        return SIZE_MAX;
    }
    size_t mask = 2 * table->list.capacity - 1;
    for(size_t slot = hash(key) & mask; table->list.index[slot]; slot = (slot + 1) & mask){
        size_t position = table->list.index[slot] - 1;
        if(!strcmp(table->list.keys[position], key)) return position;
    }
    return SIZE_MAX;
}

static void index_key(struct newm_value* table, size_t position){
    size_t mask = 2 * table->list.capacity - 1, slot = hash(table->list.keys[position]) & mask;
    while(table->list.index[slot]) slot = (slot + 1) & mask;
    table->list.index[slot] = position + 1;
}

static void rebuild_index(struct newm_value* table){
    free(table->list.index);
    table->list.index = calloc(2 * table->list.capacity, sizeof(uint32_t));
    if(!table->list.index) abort();
    for(size_t i=0; i<table->list.n; i++) index_key(table, i);
}

void newm_table_set(struct newm_value* table, const char* key, struct newm_value* item){
    size_t existing = find(table, key);
    if(existing != SIZE_MAX){
        newm_unref(table->list.items[existing]);
        table->list.items[existing] = item;
        return;
    }
    bool grows = table->list.n == table->list.capacity;
    append(table, item);
    table->list.keys[table->list.n - 1] = strdup(key);
    if(table->list.capacity <= SMALL_TABLE) return;
    if(grows) rebuild_index(table);
    else index_key(table, table->list.n - 1);
}

struct newm_value* newm_ref(struct newm_value* value){
    if(value) value->refs++;
    return value;
}

void newm_unref(struct newm_value* value){
    if(!value || --value->refs > 0) return;

    switch(value->type){
    case NEWM_STRING:
        free(value->string);
        break;
    case NEWM_LIST:
    case NEWM_TABLE:
        for(size_t i=0; i<value->list.n; i++){
            newm_unref(value->list.items[i]);
            if(value->type == NEWM_TABLE) free(value->list.keys[i]);
        }
        free(value->list.items);
        free(value->list.keys);
        free(value->list.index);
        break;
    case NEWM_FUNCTION:
        if(value->function.destroy) value->function.destroy(value->function.data);
        free(value->function.name);
        break;
    default:
        break;
    }
    free(value);
}

struct newm_value* newm_get(const struct newm_value* table, const char* key){
    if(newm_type(table) != NEWM_TABLE) return NULL;
    size_t position = find(table, key);
    return position == SIZE_MAX ? NULL : table->list.items[position];
}

size_t newm_length(const struct newm_value* list){
    return newm_type(list) == NEWM_LIST ? list->list.n : 0;
}

struct newm_value* newm_at(const struct newm_value* list, size_t index){
    return index < newm_length(list) ? list->list.items[index] : NULL;
}

double newm_to_number(const struct newm_value* value, double fallback){
    if(newm_type(value) == NEWM_NUMBER) return value->number;
    if(newm_type(value) == NEWM_BOOL) return value->boolean;
    return fallback;
}

const char* newm_to_string(const struct newm_value* value, const char* fallback){
    return newm_type(value) == NEWM_STRING ? value->string : fallback;
}

bool newm_to_bool(const struct newm_value* value, bool fallback){
    if(newm_type(value) == NEWM_BOOL) return value->boolean;
    if(newm_type(value) == NEWM_NUMBER) return value->number != 0.;
    return fallback;
}

struct newm_value* newm_call(struct newm_value* function, size_t argc, struct newm_value* const* argv){
    if(newm_type(function) != NEWM_FUNCTION) return NULL;

    /* It might replace the configuration it is part of */
    newm_ref(function);
    struct newm_value* result = function->function.call(function->function.data, argc, argv);
    newm_unref(function);
    return result;
}

struct json_object* newm_to_json(const struct newm_value* value){
    struct json_object* json;
    switch(newm_type(value)){
    case NEWM_BOOL:
        return json_object_new_boolean(value->boolean);
    case NEWM_NUMBER:
        if(value->number == rint(value->number) && fabs(value->number) < 1e15) return json_object_new_int64(value->number);
        return json_object_new_double(value->number);
    case NEWM_STRING:
        return json_object_new_string(value->string);
    case NEWM_LIST:
        json = json_object_new_array();
        for(size_t i=0; i<value->list.n; i++) json_object_array_add(json, newm_to_json(value->list.items[i]));
        return json;
    case NEWM_TABLE:
        json = json_object_new_object();
        for(size_t i=0; i<value->list.n; i++) json_object_object_add(json, value->list.keys[i], newm_to_json(value->list.items[i]));
        return json;
    default:
        return NULL;
    }
}

struct newm_value* newm_from_json(struct json_object* json){
    struct newm_value* value;
    switch(json_object_get_type(json)){
    case json_type_boolean:
        return newm_bool(json_object_get_boolean(json));
    case json_type_int:
    case json_type_double:
        return newm_number(json_object_get_double(json));
    case json_type_string:
        return newm_string(json_object_get_string(json));
    case json_type_array:
        value = newm_list();
        for(size_t i=0; i<json_object_array_length(json); i++) newm_list_add(value, newm_from_json(json_object_array_get_idx(json, i)));
        return value;
    case json_type_object:
        value = newm_table();
        json_object_object_foreach(json, key, item) newm_table_set(value, key, newm_from_json(item));
        return value;
    default:
        return NULL;
    }
}
