/* A frontend without a language: The configuration is JSON */
#include <json.h>
#include <string.h>

#include "newm/newm.h"

static struct newm_value* load(const char* path, char** error){
    struct json_object* json = json_object_from_file(path);
    if(!json){
        *error = strdup(json_util_get_last_err());
        return NULL;
    }
    struct newm_value* config = newm_from_json(json);
    json_object_put(json);
    return config;
}

int main(int argc, char** argv){
    static const struct newm_frontend frontend = {
        .name = "newm-test",
        .extension = "json",
        .default_config = "/nonexistent",
        .session_command = "newm-test",
        .load = load
    };
    return newm_main(argc, argv, &frontend);
}
