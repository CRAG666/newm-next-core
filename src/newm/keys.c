#include <ctype.h>
#include <json.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <wlr/types/wlr_keyboard.h>
#include <wlr/util/log.h>

#include "newm/newm.h"
#include "keys.h"

static const struct { char name; uint32_t mask; } modifier_names[] = {
    { 'S', WLR_MODIFIER_SHIFT }, { 'L', WLR_MODIFIER_LOGO }, { 'C', WLR_MODIFIER_CTRL }, { 'A', WLR_MODIFIER_ALT },
    { '1', WLR_MODIFIER_MOD2 }, { '2', WLR_MODIFIER_MOD3 }, { '3', WLR_MODIFIER_MOD5 }
};

uint32_t newm_modifiers(uint32_t depressed){
    return depressed & ~(uint32_t)WLR_MODIFIER_CAPS;
}

static uint32_t find_modifier(const char* name, size_t length){
    for(size_t i=0; length == 1 && i<sizeof(modifier_names) / sizeof(modifier_names[0]); i++){
        if(modifier_names[i].name == name[0]) return modifier_names[i].mask;
    }
    return 0;
}

bool newm_has_modifier(uint32_t modifiers, const char* name){
    return !name || !*name || (modifiers & find_modifier(name, strlen(name)));
}

static void parse_press(struct newm_press* press, const char* text){
    const char* separator;
    while((separator = strchr(text, '-')) && (separator[1] || separator != text)){
        press->modifiers |= find_modifier(text, separator - text);
        text = separator + 1;
    }
    if(!strcasecmp(text, "spc")) text = "space";
    snprintf(press->keysym, sizeof(press->keysym), "%s", text);
    if(isupper((unsigned char)press->keysym[0]) && !press->keysym[1]){
        press->modifiers |= WLR_MODIFIER_SHIFT;
        press->keysym[0] = tolower((unsigned char)press->keysym[0]);
    }
}

/* arguments: Those after the first two, NULL if there are none */
static void add_binding(struct newm_keys* keys, const char* text, struct newm_value* action, const struct newm_value* arguments){
    if(!text || newm_type(action) != NEWM_FUNCTION){
        wlr_log(WLR_ERROR, "Config: Key binding '%s' needs a function", text ? text : "");
        return;
    }
    struct newm_binding* binding = &keys->bindings[keys->n++];
    *binding = (struct newm_binding){ .keys = strdup(text), .action = newm_ref(action), .arguments = newm_list() };
    for(size_t i=2; i<newm_length(arguments); i++) newm_list_add(binding->arguments, newm_ref(newm_at(arguments, i)));

    char* copy = strdup(text), *rest = copy, *word;
    while((word = strsep(&rest, " "))){
        if(!*word) continue;
        binding->presses = realloc(binding->presses, (binding->n + 1) * sizeof(struct newm_press));
        if(!binding->presses) abort();
        binding->presses[binding->n] = (struct newm_press){ 0 };
        parse_press(&binding->presses[binding->n++], word);
    }
    free(copy);
}

void newm_keys_set(struct newm_keys* keys, const struct newm_value* bindings){
    newm_keys_finish(keys);
    enum newm_type type = newm_type(bindings);
    if(type != NEWM_LIST && type != NEWM_TABLE) return;

    keys->bindings = calloc(bindings->list.n + 1, sizeof(struct newm_binding));
    if(!keys->bindings) abort();
    for(size_t i=0; i<bindings->list.n; i++){
        struct newm_value* item = bindings->list.items[i];
        if(type == NEWM_TABLE) add_binding(keys, bindings->list.keys[i], item, NULL);
        else add_binding(keys, newm_to_string(newm_at(item, 0), NULL), newm_at(item, 1), item);
    }
}

void newm_keys_finish(struct newm_keys* keys){
    for(size_t i=0; i<keys->n; i++){
        free(keys->bindings[i].keys);
        free(keys->bindings[i].presses);
        newm_unref(keys->bindings[i].arguments);
        newm_unref(keys->bindings[i].action);
    }
    free(keys->bindings);
    *keys = (struct newm_keys){ 0 };
}

/* Possibly replaces the bindings */
static void run(const struct newm_binding* binding){
    struct newm_value* action = newm_ref(binding->action), *arguments = newm_ref(binding->arguments);
    newm_unref(newm_call(action, arguments->list.n, arguments->list.items));
    newm_unref(action);
    newm_unref(arguments);
}

static void reset(struct newm_binding* binding){
    binding->at = 0;
    for(size_t i=0; i<binding->n; i++) binding->presses[i].armed = false;
}

void newm_keys_reset(struct newm_keys* keys){
    for(size_t i=0; i<keys->n; i++) reset(&keys->bindings[i]);
}

enum outcome { NO_MATCH, PARTIAL, MATCH };

struct event {
    const char* keysym; // NULL if modifiers have changed
    bool pressed;
    uint32_t modifiers, last;
};

static enum outcome process_press(struct newm_press* press, const struct event* event, bool locked){
    if(locked && strncmp(press->keysym, "XF86", 4)) return NO_MATCH;

    if(!press->keysym[0]){
        if(event->keysym){
            press->armed = false;
            return NO_MATCH;
        }
        if(event->modifiers & ~event->last){
            press->armed = event->modifiers == press->modifiers;
            return press->armed ? PARTIAL : NO_MATCH;
        }
        if(press->armed && (event->last & ~event->modifiers) == press->modifiers){
            press->armed = false;
            return MATCH;
        }
        return NO_MATCH;
    }

    if(!event->keysym) return PARTIAL;
    if(strcmp(event->keysym, press->keysym)) return NO_MATCH;
    if(event->pressed && event->modifiers == press->modifiers){
        press->armed = true;
        return PARTIAL;
    }
    if(!event->pressed && press->armed){
        press->armed = false;
        return MATCH;
    }
    return NO_MATCH;
}

static enum outcome process_binding(struct newm_binding* binding, const struct event* event, bool locked){
    struct newm_press* press = &binding->presses[binding->at];
    struct event step = *event;
    if(binding->at > 0 && event->keysym){
        /* Released is one of an earlier step */
        if(!event->pressed && !(press->armed && !strcmp(event->keysym, press->keysym))) return PARTIAL;
        if(event->modifiers != press->modifiers) for(size_t i=0; i<binding->at; i++) step.modifiers &= ~binding->presses[i].modifiers;
    }
    enum outcome outcome = process_press(press, &step, locked);
    /* Typing fast, the next key is pressed before this one is released */
    if(outcome == PARTIAL && event->pressed && binding->at + 1 < binding->n){
        press->armed = false;
        binding->at++;
    }
    return outcome;
}

static bool process(struct newm_keys* keys, const struct event* event, bool locked){
    bool captured = false;
    const struct newm_binding* complete = NULL;
    /* Those which have been started go first: With the modifier still held, "L-a n" is not "L-n" */
    for(int started=1; started>=0; started--){
        bool continued = captured && event->pressed;
        for(size_t i=0; i<keys->n; i++){
            struct newm_binding* binding = &keys->bindings[i];
            if(!binding->n || (binding->at > 0) != started) continue;
            if(complete || continued){
                reset(binding);
                continue;
            }
            enum outcome outcome = process_binding(binding, event, locked);
            if(outcome == NO_MATCH){
                binding->at = 0;
                continue;
            }
            captured = true;
            if(outcome == MATCH && ++binding->at == binding->n){
                binding->at = 0;
                complete = binding;
            }
        }
    }
    if(!complete) return captured;
    for(size_t i=0; i<keys->n; i++) if(keys->bindings[i].at > 0) reset(&keys->bindings[i]);
    run(complete);
    return captured;
}

bool newm_keys_key(struct newm_keys* keys, bool pressed, const char* keysym, uint32_t modifiers, bool locked){
    return process(keys, &(struct event){ .keysym = keysym, .pressed = pressed, .modifiers = modifiers }, locked);
}

void newm_keys_modifiers(struct newm_keys* keys, uint32_t modifiers, uint32_t last, bool locked){
    process(keys, &(struct event){ .modifiers = modifiers, .last = last }, locked);
}

bool newm_keys_run(struct newm_keys* keys, const char* text){
    for(size_t i=0; i<keys->n; i++){
        if(strcmp(keys->bindings[i].keys, text)) continue;
        run(&keys->bindings[i]);
        return true;
    }
    return false;
}

/* e.g. "move -1 0" */
static struct json_object* describe_action(const struct newm_binding* binding){
    const char* name = binding->action->function.name;
    struct json_object* words = json_object_new_string(name ? name : "function");
    for(size_t i=0; i<newm_length(binding->arguments); i++){
        const struct newm_value* argument = newm_at(binding->arguments, i);
        enum newm_type type = newm_type(argument);
        struct json_object* word = type == NEWM_FUNCTION ? argument->function.name ? json_object_new_string(argument->function.name) : NULL : newm_to_json(argument);
        bool is_string = json_object_is_type(word, json_type_string);
        char* joined;
        if(asprintf(&joined, "%s %s", json_object_get_string(words), word ? is_string ? json_object_get_string(word) : json_object_to_json_string_ext(word, JSON_C_TO_STRING_PLAIN | JSON_C_TO_STRING_NOSLASHESCAPE) : "function") < 0) abort();
        json_object_set_string(words, joined);
        json_object_put(word);
        free(joined);
    }
    return words;
}

struct json_object* newm_keys_describe(const struct newm_keys* keys){
    struct json_object* list = json_object_new_array();
    for(size_t i=0; i<keys->n; i++){
        struct json_object* binding = json_object_new_object();
        json_object_object_add(binding, "keys", json_object_new_string(keys->bindings[i].keys));
        json_object_object_add(binding, "action", describe_action(&keys->bindings[i]));
        json_object_array_add(list, binding);
    }
    return list;
}
