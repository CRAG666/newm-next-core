#define _GNU_SOURCE

#include <ctype.h>
#include <math.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "connection.h"
#include "toon.h"

#define INDENT 2
#define MAX_DIGITS 17 // Of a double

struct writer {
    FILE* file;
    bool has_line;
};

static void start_line(struct writer* writer, int depth){
    if(writer->has_line) fputc('\n', writer->file);
    writer->has_line = true;
    fprintf(writer->file, "%*s", INDENT * depth, "");
}

/*
 * Kinds of values
 */
static bool is_array(struct json_object* value){ return json_object_is_type(value, json_type_array); }
static bool is_object(struct json_object* value){ return json_object_is_type(value, json_type_object); }
static bool is_primitive(struct json_object* value){ return !is_array(value) && !is_object(value); }

static bool is_list_of_primitives(struct json_object* array){
    for(size_t i=0; i<json_object_array_length(array); i++) if(!is_primitive(json_object_array_get_idx(array, i))) return false;
    return true;
}

/* Fits into the same columns. For a value itself: whether it can be a row at all */
static bool fits(struct json_object* first, struct json_object* other){
    if(is_primitive(first)) return is_primitive(other);
    if(!is_object(first) || !is_object(other) || !json_object_object_length(first) || json_object_object_length(first) != json_object_object_length(other)) return false;
    json_object_object_foreach(first, key, value){
        struct json_object* same;
        if(!json_object_object_get_ex(other, key, &same) || !fits(value, same)) return false;
    }
    return true;
}

static bool is_table(struct json_object* array){
    struct json_object* first = json_object_array_get_idx(array, 0);
    for(size_t i=0; i<json_object_array_length(array); i++) if(!is_object(first) || !fits(first, json_object_array_get_idx(array, i))) return false;
    return true;
}

static struct json_object* get_first(struct json_object* object){
    json_object_object_foreach(object, key, value){
        (void)key;
        return value;
    }
    return NULL;
}

static bool is_table_by_key(struct json_object* object){
    struct json_object* first = get_first(object);
    if(json_object_object_length(object) < 2 || !is_object(first)) return false;
    json_object_object_foreach(object, key, value){
        (void)key;
        if(!fits(first, value)) return false;
    }
    return true;
}

/*
 * Primitives
 */
static const char* skip_digits(const char* at){
    while(isdigit((unsigned char)*at)) at++;
    return at;
}

static bool is_like_number(const char* string){
    const char* at = string + (*string == '+' || *string == '-'), *end = skip_digits(at);
    if(end == at) return false;
    if(*end == '.'){
        at = end + 1;
        end = skip_digits(at);
        if(end == at) return false;
    }
    if(*end == 'e' || *end == 'E'){
        at = end + 1;
        at += *at == '+' || *at == '-';
        end = skip_digits(at);
        if(end == at) return false;
    }
    return !*end;
}

static bool needs_quotes(const char* string, size_t length){
    if(!length || strchr(" -#", string[0]) || string[length - 1] == ' ') return true;
    if(!strcmp(string, "true") || !strcmp(string, "false") || !strcmp(string, "null") || is_like_number(string)) return true;
    for(size_t i=0; i<length; i++) if((unsigned char)string[i] < ' ' || strchr(":\"\\[]{},", string[i])) return true;
    return false;
}

static void write_quoted(FILE* file, const char* string, size_t length){
    fputc('"', file);
    for(size_t i=0; i<length; i++){
        unsigned char c = string[i];
        if(c == '\\' || c == '"') fprintf(file, "\\%c", c);
        else if(c == '\n') fputs("\\n", file);
        else if(c == '\r') fputs("\\r", file);
        else if(c == '\t') fputs("\\t", file);
        else if(c < ' ') fprintf(file, "\\u%04x", c);
        else fputc(c, file);
    }
    fputc('"', file);
}

/* With as few digits as it takes to be the same again, without an exponent */
static void write_double(FILE* file, double value){
    if(!isfinite(value)){
        fputs("null", file);
        return;
    }
    char digits[32];
    int n = 0;
    do snprintf(digits, sizeof(digits), "%.*e", n, value); while(strtod(digits, NULL) != value && ++n < MAX_DIGITS);
    int decimals = n - atoi(strchr(digits, 'e') + 1);
    fprintf(file, "%.*f", decimals > 0 ? decimals : 0, value == 0. ? 0. : value);
}

static void write_primitive(FILE* file, struct json_object* value){
    if(json_object_is_type(value, json_type_double)){
        write_double(file, json_object_get_double(value));
    }else if(json_object_is_type(value, json_type_string)){
        const char* string = json_object_get_string(value);
        size_t length = json_object_get_string_len(value);
        if(needs_quotes(string, length)) write_quoted(file, string, length);
        else fputs(string, file);
    }else{
        fputs(value ? json_object_to_json_string(value) : "null", file);
    }
}

static void write_key(FILE* file, const char* key){
    bool is_plain = isalpha((unsigned char)*key) || *key == '_';
    for(const char* at = key; *at; at++) is_plain = is_plain && (isalnum((unsigned char)*at) || *at == '_' || *at == '.');
    if(is_plain) fputs(key, file);
    else write_quoted(file, key, strlen(key));
}

/*
 * Tables
 */
static void write_columns(FILE* file, struct json_object* first){
    char separator = '{';
    json_object_object_foreach(first, key, value){
        fputc(separator, file);
        write_key(file, key);
        if(is_object(value)) write_columns(file, value);
        separator = ',';
    }
    fputc('}', file);
}

/* In the order of the first one */
static void write_cells(FILE* file, struct json_object* first, struct json_object* row, bool* has_cell){
    json_object_object_foreach(first, key, value){
        struct json_object* cell = json_object_object_get(row, key);
        if(is_object(value)){
            write_cells(file, value, cell, has_cell);
            continue;
        }
        if(*has_cell) fputc(',', file);
        *has_cell = true;
        write_primitive(file, cell);
    }
}

/*
 * What is after a key, or alone. depth: of its line
 */
static void write_field(struct writer* writer, int depth, const char* key, struct json_object* value);

static void write_fields(struct writer* writer, int depth, struct json_object* object, bool continues_line){
    json_object_object_foreach(object, key, value){
        if(!continues_line) start_line(writer, depth);
        continues_line = false;
        write_field(writer, depth, key, value);
    }
}

static void write_array(struct writer* writer, int depth, struct json_object* array, bool may_be_table);

static void write_item(struct writer* writer, int depth, struct json_object* item){
    start_line(writer, depth);
    fputc('-', writer->file);
    if(is_object(item) && !json_object_object_length(item)) return;
    fputc(' ', writer->file);
    if(is_object(item)) write_fields(writer, depth + 1, item, true);
    else if(is_array(item)) write_array(writer, depth, item, false);
    else write_primitive(writer->file, item);
}

static void write_array(struct writer* writer, int depth, struct json_object* array, bool may_be_table){
    size_t n = json_object_array_length(array);
    fprintf(writer->file, "[%zu]", n);
    if(is_list_of_primitives(array)){
        fputc(':', writer->file);
        for(size_t i=0; i<n; i++){
            fputc(i ? ',' : ' ', writer->file);
            write_primitive(writer->file, json_object_array_get_idx(array, i));
        }
        return;
    }
    struct json_object* first = json_object_array_get_idx(array, 0);
    bool as_table = may_be_table && is_table(array);
    if(as_table) write_columns(writer->file, first);
    fputc(':', writer->file);
    for(size_t i=0; i<n; i++){
        struct json_object* item = json_object_array_get_idx(array, i);
        if(!as_table){
            write_item(writer, depth + 1, item);
            continue;
        }
        start_line(writer, depth + 1);
        write_cells(writer->file, first, item, &(bool){ false });
    }
}

static void write_table_by_key(struct writer* writer, int depth, struct json_object* object){
    struct json_object* first = get_first(object);
    fprintf(writer->file, "[%d:]", json_object_object_length(object));
    write_columns(writer->file, first);
    fputc(':', writer->file);
    json_object_object_foreach(object, key, value){
        start_line(writer, depth + 1);
        write_key(writer->file, key);
        fputs(": ", writer->file);
        write_cells(writer->file, first, value, &(bool){ false });
    }
}

static void write_field(struct writer* writer, int depth, const char* key, struct json_object* value){
    write_key(writer->file, key);
    if(is_array(value) && !json_object_array_length(value)){
        fputs(": []", writer->file);
    }else if(is_array(value)){
        write_array(writer, depth, value, true);
    }else if(is_object(value) && is_table_by_key(value)){
        write_table_by_key(writer, depth, value);
    }else if(is_object(value)){
        fputc(':', writer->file);
        write_fields(writer, depth + 1, value, false);
    }else{
        fputs(": ", writer->file);
        write_primitive(writer->file, value);
    }
}

char* to_toon(struct json_object* value){
    char* text = NULL;
    size_t size;
    struct writer writer = { .file = open_memstream(&text, &size) };
    if(!writer.file) die("Out of memory");
    if(is_object(value) && !is_table_by_key(value)){
        write_fields(&writer, 0, value, false);
    }else{
        start_line(&writer, 0);
        if(is_object(value)) write_table_by_key(&writer, 0, value);
        else if(is_array(value) && !json_object_array_length(value)) fputs("[]", writer.file);
        else if(is_array(value)) write_array(&writer, 0, value, true);
        else write_primitive(writer.file, value);
    }
    if(fclose(writer.file)) die("Out of memory");
    return text;
}
