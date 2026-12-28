#include <GLES3/gl3.h>
#include <GLES2/gl2ext.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdio.h>
#include <string.h>
#include "wm/wm_upload.h"

#define STAGING_SIZE ((size_t)512 << 10)
#define SMALL_UPLOAD ((size_t)64 << 10) // Copied into the commands by the driver
#define PIXEL_SIZE 4

static struct {
    bool active;
    GLuint buffer;
    size_t used;
} staging;

void __real_glTexImage2D(GLenum target, GLint level, GLint internal, GLsizei width, GLsizei height, GLint border, GLenum format, GLenum type, const void* pixels);
void __real_glTexSubImage2D(GLenum target, GLint level, GLint x, GLint y, GLsizei width, GLsizei height, GLenum format, GLenum type, const void* pixels);

/* Captures with three bytes per pixel fail if their rows are not a multiple of four bytes long, e.g. 1366 pixels */
void __real_glGetIntegerv(GLenum name, GLint* value);
void __wrap_glGetIntegerv(GLenum name, GLint* value){
    __real_glGetIntegerv(name, value);
    if(name != GL_IMPLEMENTATION_COLOR_READ_FORMAT || *value != GL_RGB) return;
    GLint type;
    __real_glGetIntegerv(GL_IMPLEMENTATION_COLOR_READ_TYPE, &type);
    if(type == GL_UNSIGNED_BYTE) *value = GL_RGBA;
}

void wm_upload_init(){
    int version = 0;
    const char* vendor = (const char*)glGetString(GL_VENDOR);
    sscanf((const char*)glGetString(GL_VERSION), "OpenGL ES %d", &version);
    staging.active = version >= 3 && vendor && strstr(vendor, "NVIDIA");
    if(!staging.active) return;
    glGenBuffers(1, &staging.buffer);
    glBindBuffer(GL_PIXEL_UNPACK_BUFFER, staging.buffer);
    glBufferData(GL_PIXEL_UNPACK_BUFFER, STAGING_SIZE, NULL, GL_STREAM_DRAW);
    glBindBuffer(GL_PIXEL_UNPACK_BUFFER, 0);
}

/* Returns the number of rows, which are only limited by the end of the buffer */
static GLsizei stage(const char* pixels, size_t stride, size_t row, GLsizei rows){
    if(staging.used + row > STAGING_SIZE) staging.used = 0;
    size_t space = STAGING_SIZE - staging.used;
    if((size_t)rows > space / row) rows = space / row;
    /* Everything after what is used has been waited for by the last mapping of the whole buffer */
    char* mapped = glMapBufferRange(GL_PIXEL_UNPACK_BUFFER, staging.used, space, GL_MAP_WRITE_BIT | (staging.used ? GL_MAP_UNSYNCHRONIZED_BIT : 0));
    if(!mapped) return 0;
    for(GLsizei y=0; y<rows; y++) memcpy(mapped + y * row, pixels + y * stride, row);
    return glUnmapBuffer(GL_PIXEL_UNPACK_BUFFER) ? rows : 0;
}

void __wrap_glTexSubImage2D(GLenum target, GLint level, GLint x, GLint y, GLsizei width, GLsizei height, GLenum format, GLenum type, const void* pixels){
    size_t row = (size_t)width * PIXEL_SIZE;
    if(!staging.active || type != GL_UNSIGNED_BYTE || (format != GL_BGRA_EXT && format != GL_RGBA) || row * height < SMALL_UPLOAD || row > STAGING_SIZE){
        __real_glTexSubImage2D(target, level, x, y, width, height, format, type, pixels);
        return;
    }
    GLint row_length, skip_pixels, skip_rows;
    glGetIntegerv(GL_UNPACK_ROW_LENGTH, &row_length);
    glGetIntegerv(GL_UNPACK_SKIP_PIXELS, &skip_pixels);
    glGetIntegerv(GL_UNPACK_SKIP_ROWS, &skip_rows);
    size_t stride = row_length ? (size_t)row_length * PIXEL_SIZE : row;
    const char* from = (const char*)pixels + skip_rows * stride + (size_t)skip_pixels * PIXEL_SIZE;

    glPixelStorei(GL_UNPACK_ROW_LENGTH, 0);
    glPixelStorei(GL_UNPACK_SKIP_PIXELS, 0);
    glPixelStorei(GL_UNPACK_SKIP_ROWS, 0);
    glBindBuffer(GL_PIXEL_UNPACK_BUFFER, staging.buffer);
    GLsizei done = 0;
    while(done < height){
        GLsizei rows = stage(from + done * stride, stride, row, height - done);
        if(!rows) break;
        __real_glTexSubImage2D(target, level, x, y + done, width, rows, format, type, (const void*)staging.used);
        staging.used += rows * row;
        done += rows;
    }
    glBindBuffer(GL_PIXEL_UNPACK_BUFFER, 0);
    glPixelStorei(GL_UNPACK_ROW_LENGTH, row_length);
    if(done < height) __real_glTexSubImage2D(target, level, x, y + done, width, height - done, format, type, from + done * stride);
    glPixelStorei(GL_UNPACK_SKIP_PIXELS, skip_pixels);
    glPixelStorei(GL_UNPACK_SKIP_ROWS, skip_rows);
}

void __wrap_glTexImage2D(GLenum target, GLint level, GLint internal, GLsizei width, GLsizei height, GLint border, GLenum format, GLenum type, const void* pixels){
    GLenum sized = internal == GL_BGRA_EXT ? GL_BGRA8_EXT : internal == GL_RGBA ? GL_RGBA8 : 0;
    if(!staging.active || !pixels || type != GL_UNSIGNED_BYTE || !sized){
        __real_glTexImage2D(target, level, internal, width, height, border, format, type, pixels);
        return;
    }
    glTexStorage2D(target, 1, sized, width, height);
    __wrap_glTexSubImage2D(target, level, 0, 0, width, height, format, type, pixels);
}
