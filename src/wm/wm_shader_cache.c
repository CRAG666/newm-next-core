#define _GNU_SOURCE

#include <GLES3/gl3.h>
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#include <wlr/util/log.h>
#include "wm/wm_shader_cache.h"

#define MAX_CACHE_SIZE (16 << 20)

#define HASH_SEED 0xcbf29ce484222325

/* The driver crashes with a damaged program */
struct header {
    uint64_t key;
    uint64_t checksum;
};

struct entry {
    uint64_t sources;
    uint32_t format;
    uint32_t length;
};

static struct {
    bool active;
    FILE* recording;
    char* programs;
    size_t size;
} cache;

void __real_glCompileShader(GLuint shader);
void __real_glGetShaderiv(GLuint shader, GLenum name, GLint* value);
void __real_glLinkProgram(GLuint program);

static uint64_t hash(uint64_t seed, const void* bytes, size_t length){
    const unsigned char* at = bytes;
    for(size_t i=0; i<length; i++) seed = (seed ^ at[i]) * 0x100000001b3;
    return seed;
}

static uint64_t hash_sources(const GLuint* shaders, GLsizei n_shaders){
    uint64_t sources = HASH_SEED;
    for(GLsizei i=0; i<n_shaders; i++){
        GLint length = 0;
        __real_glGetShaderiv(shaders[i], GL_SHADER_SOURCE_LENGTH, &length);
        char source[length + 1];
        glGetShaderSource(shaders[i], length + 1, NULL, source);
        sources = hash(sources, source, length);
    }
    return sources;
}

/* Of the driver and of this library, 0 if it is unknown. Mesa has no version here, but refuses programs of another one itself */
static uint64_t build_key(){
    char version[64];
    size_t length = 0;
    FILE* file = fopen("/sys/module/nvidia/version", "r");
    if(file){
        length = fread(version, 1, sizeof(version), file);
        fclose(file);
    }

    Dl_info library;
    struct stat info;
    if(!dladdr(&cache, &library) || stat(library.dli_fname, &info)) return 0;
    uint64_t key = hash(HASH_SEED, version, length);
    key = hash(key, &info.st_mtim, sizeof(info.st_mtim));
    return hash(key, &info.st_size, sizeof(info.st_size));
}

static char* cache_path(const char* suffix){
    const char* base = getenv("XDG_CACHE_HOME");
    const char* home = getenv("HOME");
    bool absolute = base && *base == '/';
    if(!absolute && !home) return NULL;
    char* path;
    if(asprintf(&path, "%s%s/newm/shaders%s", absolute ? base : home, absolute ? "" : "/.cache", suffix) < 0) return NULL;
    return path;
}

static bool make_parents(char* path){
    for(char* slash = strchr(path + 1, '/'); slash; slash = strchr(slash + 1, '/')){
        *slash = 0;
        bool failed = mkdir(path, 0700) && errno != EEXIST;
        *slash = '/';
        if(failed) return false;
    }
    return true;
}

static bool load(){
    char* path = cache_path("");
    FILE* file = path ? fopen(path, "re") : NULL;
    free(path);
    if(!file) return false;

    struct header header;
    struct stat info;
    bool valid = fread(&header, sizeof(header), 1, file) == 1 && header.key && header.key == build_key() &&
        !fstat(fileno(file), &info) && info.st_size <= MAX_CACHE_SIZE;
    if(valid){
        cache.size = info.st_size - sizeof(header);
        cache.programs = malloc(cache.size);
        valid = cache.programs && fread(cache.programs, 1, cache.size, file) == cache.size &&
            hash(HASH_SEED, cache.programs, cache.size) == header.checksum;
    }
    fclose(file);
    if(!valid){
        free(cache.programs);
        cache.programs = NULL;
        cache.size = 0;
    }
    return valid;
}

bool wm_shader_cache_valid(){
    return cache.programs || load();
}

void wm_shader_cache_begin(){
    cache.active = cache.size > 0; // Not every driver hands out its programs
}

void wm_shader_cache_end(){
    cache.active = false;
    free(cache.programs);
    cache.programs = NULL;
    cache.size = 0;
}

void wm_shader_cache_record(){
    cache.recording = open_memstream(&cache.programs, &cache.size);
    if(!cache.recording) abort();
    cache.active = true;
}

void wm_shader_cache_save(){
    if(fclose(cache.recording)) abort();
    struct header header = { .key = build_key(), .checksum = hash(HASH_SEED, cache.programs, cache.size) };
    char* written = cache_path(".XXXXXX");
    char* path = cache_path("");
    int fd = header.key && path && written && make_parents(written) ? mkostemp(written, O_CLOEXEC) : -1;
    bool saved = false;
    if(fd >= 0){
        saved = write(fd, &header, sizeof(header)) == sizeof(header) && write(fd, cache.programs, cache.size) == (ssize_t)cache.size;
        saved = !close(fd) && saved && !rename(written, path);
        if(!saved) unlink(written);
    }
    if(!saved) wlr_log_errno(WLR_ERROR, "Cannot write the shader cache %s", path ? path : "");
    free(written);
    free(path);
}

static bool link_cached(GLuint program, uint64_t sources){
    struct entry entry;
    for(size_t at=0; at + sizeof(entry) <= cache.size; at += entry.length){
        memcpy(&entry, cache.programs + at, sizeof(entry));
        at += sizeof(entry);
        if(entry.length > cache.size - at) return false;
        if(entry.sources != sources) continue;
        glProgramBinary(program, entry.format, cache.programs + at, entry.length);
        GLint linked = GL_FALSE;
        glGetProgramiv(program, GL_LINK_STATUS, &linked);
        return linked;
    }
    return false;
}

static void record(GLuint program, uint64_t sources){
    GLint length = 0;
    glGetProgramiv(program, GL_PROGRAM_BINARY_LENGTH, &length);
    char* binary = length > 0 ? malloc(length) : NULL;
    if(!binary) return;
    GLenum format;
    GLsizei written = 0;
    glGetProgramBinary(program, length, &written, &format, binary);
    struct entry entry = { .sources = sources, .format = format, .length = written };
    if(written > 0){
        fwrite(&entry, sizeof(entry), 1, cache.recording);
        fwrite(binary, 1, written, cache.recording);
    }
    free(binary);
}

/* To be written again at the next start, e.g. if it is from another GPU or version of Mesa */
static void discard(){
    wlr_log(WLR_INFO, "Compiling a shader which is not in the cache");
    char* path = cache_path("");
    if(path && unlink(path) && errno != ENOENT) wlr_log_errno(WLR_ERROR, "Cannot remove %s", path);
    free(path);
}

/* Put off until the program is linked, as it may be known already */
void __wrap_glCompileShader(GLuint shader){
    if(!cache.active) __real_glCompileShader(shader);
}

void __wrap_glGetShaderiv(GLuint shader, GLenum name, GLint* value){
    if(cache.active && name == GL_COMPILE_STATUS) *value = GL_TRUE;
    else __real_glGetShaderiv(shader, name, value);
}

void __wrap_glLinkProgram(GLuint program){
    if(!cache.active){
        __real_glLinkProgram(program);
        return;
    }
    GLuint shaders[2];
    GLsizei n_shaders = 0;
    glGetAttachedShaders(program, 2, &n_shaders, shaders);
    uint64_t sources = hash_sources(shaders, n_shaders);
    if(!cache.recording && link_cached(program, sources)) return;

    if(!cache.recording) discard();
    for(GLsizei i=0; i<n_shaders; i++) __real_glCompileShader(shaders[i]);
    if(cache.recording) glProgramParameteri(program, GL_PROGRAM_BINARY_RETRIEVABLE_HINT, GL_TRUE);
    __real_glLinkProgram(program);
    if(cache.recording) record(program, sources);
}
