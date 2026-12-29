#ifndef TOON_H
#define TOON_H

#include <json.h>

/* Token-Oriented Object Notation, https://github.com/toon-format/spec: Lists of the same kind of objects are tables, which takes agents less to read */
char* to_toon(struct json_object* value);

#endif
