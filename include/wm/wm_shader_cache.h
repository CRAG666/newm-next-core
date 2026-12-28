#ifndef WM_SHADER_CACHE_H
#define WM_SHADER_CACHE_H

#include <stdbool.h>

/*
 * NVIDIA's shader compiler keeps 42 MB from the first shader on, the one of Mesa less. Between begin and end, programs are taken
 * from a file of linked ones, and only compiled if they are not in there - wlroots' own as well, see --wrap in meson.build
 */
void wm_shader_cache_begin();
void wm_shader_cache_end();

/* False if the file is missing or belongs to another driver or build */
bool wm_shader_cache_valid();

/* Compile everything until wm_shader_cache_save */
void wm_shader_cache_record();
void wm_shader_cache_save();

#endif
